#include "app_controller.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_config.h"
#include "artwork_mgr.h"
#include "matter_controller.h"
#include "sonos_soap.h"
#include "sonos_types.h"
#include "wifi_mgr.h"
#include "wifi_portal.h"

static const char *TAG = "app_ctrl";

#define CMD_QUEUE_LEN           12
#define VOL_DEBOUNCE_MS         120
#define VOL_POLL_HOLDOFF_MS     1200
#define SONOS_POLL_INTERVAL_MS  2500
#define SONOS_REDISCOVER_MS     10000
#define WIFI_STATUS_REFRESH_MS  1000
#define SONOS_WORKER_STACK_SZ   8192
#define SONOS_WORKER_PRIO       4

typedef enum {
    SONOS_CMD_DISCOVER = 0,
    SONOS_CMD_POLL_NOW,
    SONOS_CMD_SET_VOLUME,
    SONOS_CMD_SET_MUTE,
    SONOS_CMD_PLAY,
    SONOS_CMD_PAUSE,
    SONOS_CMD_NEXT,
    SONOS_CMD_PREVIOUS,
    SONOS_CMD_LOAD_FAVORITES,
    SONOS_CMD_PLAY_FAVORITE,
    SONOS_CMD_WIFI_RECONFIGURED,
} sonos_cmd_type_t;

typedef struct {
    sonos_cmd_type_t type;
    sonos_room_t room;
    bool group_vol;
    bool shuffle;
    int value;               /* volume 0..100 or mute 0/1 */
    sonos_favorite_t *fav;   /* heap-allocated copy for SONOS_CMD_PLAY_FAVORITE */
} sonos_cmd_t;

static SemaphoreHandle_t s_mutex = NULL;
static QueueHandle_t s_cmd_queue = NULL;
static TaskHandle_t s_worker_task = NULL;

/* Placed in PSRAM (.extram_bss) via main/linker.lf */
static app_state_snapshot_t s_state;

/* Optimistic volume debounce & poll holdoff state (protected by s_mutex) */
static bool s_vol_dirty = false;
static int s_pending_vol = 0;
static int64_t s_vol_last_change_ms = 0;
static int64_t s_vol_optimistic_ms = 0;

/* Last track metadata sent to artwork_mgr (accessed on worker task + reset on room select) */
static char s_last_art_artist[96] = {0};
static char s_last_art_title[128] = {0};
static char s_last_art_uri[384] = {0};
static bool s_last_art_active = false;

static inline int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void set_toast_locked(const char *msg)
{
    if (!msg) return;
    snprintf(s_state.toast_msg, sizeof(s_state.toast_msg), "%s", msg);
    s_state.toast_seq++;
    s_state.state_version++;
}

static void set_toast(const char *msg)
{
    if (!s_mutex || !msg) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    set_toast_locked(msg);
    xSemaphoreGive(s_mutex);
}

static int compare_favorites_asc(const void *a, const void *b)
{
    const sonos_favorite_t *fa = (const sonos_favorite_t *)a;
    const sonos_favorite_t *fb = (const sonos_favorite_t *)b;
    const unsigned char *pa = (const unsigned char *)fa->title;
    const unsigned char *pb = (const unsigned char *)fb->title;

    while (*pa && *pb) {
        int ca = (*pa < 0x80) ? tolower(*pa) : (int)*pa;
        int cb = (*pb < 0x80) ? tolower(*pb) : (int)*pb;
        if (ca != cb) {
            return ca - cb;
        }
        pa++;
        pb++;
    }
    if (*pa != *pb) {
        return (int)*pa - (int)*pb;
    }
    return strcmp(fa->title, fb->title);
}

static void enqueue_cmd(const sonos_cmd_t *cmd)
{
    if (s_cmd_queue == NULL || cmd == NULL) {
        if (cmd != NULL && cmd->fav != NULL) {
            free(cmd->fav);
        }
        return;
    }
    if (xQueueSend(s_cmd_queue, cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Sonos cmd queue full, dropping cmd %d", (int)cmd->type);
        if (cmd->fav != NULL) {
            free(cmd->fav);
        }
    }
}

static void enqueue_simple_cmd(sonos_cmd_type_t type)
{
    if (!s_mutex) return;

    sonos_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = type;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
        cmd.room = s_state.rooms[s_state.active_room_idx];
    }
    cmd.group_vol = s_state.group_vol;
    xSemaphoreGive(s_mutex);

    enqueue_cmd(&cmd);
}

static void refresh_network_status_locked(void)
{
    bool wifi_up = wifi_mgr_is_connected();
    char ip_buf[16] = "0.0.0.0";
    (void)wifi_mgr_get_ip_str(ip_buf, sizeof(ip_buf));
    int rssi = wifi_up ? wifi_mgr_get_rssi() : -127;
    bool portal = wifi_portal_is_running();

    bool changed = (s_state.wifi_connected != wifi_up) ||
                   (strcmp(s_state.ip, ip_buf) != 0) ||
                   (s_state.rssi != rssi) ||
                   (s_state.portal_active != portal);

    s_state.wifi_connected = wifi_up;
    snprintf(s_state.ip, sizeof(s_state.ip), "%s", ip_buf);
    s_state.rssi = rssi;
    s_state.portal_active = portal;
    if (changed) {
        s_state.state_version++;
    }
}

static void sync_artwork_for_now_playing(const sonos_now_playing_t *np)
{
    bool has_meta = (np->title[0] != '\0' || np->artist[0] != '\0' || np->album_art_uri[0] != '\0');
    bool want_art = (np->state == SONOS_STATE_PLAYING) ||
                    ((np->state == SONOS_STATE_PAUSED || np->state == SONOS_STATE_TRANSITIONING) && has_meta);

    if (want_art) {
        bool changed = false;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (!s_last_art_active ||
            strcmp(s_last_art_artist, np->artist) != 0 ||
            strcmp(s_last_art_title, np->title) != 0 ||
            strcmp(s_last_art_uri, np->album_art_uri) != 0) {
            snprintf(s_last_art_artist, sizeof(s_last_art_artist), "%s", np->artist);
            snprintf(s_last_art_title, sizeof(s_last_art_title), "%s", np->title);
            snprintf(s_last_art_uri, sizeof(s_last_art_uri), "%s", np->album_art_uri);
            s_last_art_active = true;
            changed = true;
        }
        xSemaphoreGive(s_mutex);

        if (changed) {
            artwork_mgr_request(np->artist, np->title, np->album, np->album_art_uri);
        }
    } else if (np->state == SONOS_STATE_STOPPED && !has_meta) {
        bool need_clear = false;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_last_art_active) {
            s_last_art_active = false;
            s_last_art_artist[0] = '\0';
            s_last_art_title[0] = '\0';
            s_last_art_uri[0] = '\0';
            need_clear = true;
        }
        xSemaphoreGive(s_mutex);

        if (need_clear) {
            artwork_mgr_clear();
        }
    }
}

/* -------------------------------------------------------------------------
 * Sonos Worker & Background Polling Task
 * ------------------------------------------------------------------------- */

static void worker_do_discover(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.discovering = true;
    s_state.state_version++;
    xSemaphoreGive(s_mutex);

    static sonos_room_t found[MAX_SONOS_ROOMS];
    int count = 0;
    esp_err_t err = sonos_discover_rooms(found, MAX_SONOS_ROOMS, &count);

    char last_room[APP_CONFIG_ROOM_MAX_LEN] = {0};
    bool has_last = (app_config_get_last_room(last_room, sizeof(last_room)) == ESP_OK &&
                     last_room[0] != '\0');

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.discovering = false;
    if (err == ESP_OK && count > 0) {
        if (count > MAX_SONOS_ROOMS) {
            count = MAX_SONOS_ROOMS;
        }
        memcpy(s_state.rooms, found, (size_t)count * sizeof(sonos_room_t));
        s_state.room_count = count;

        int chosen = 0;
        if (has_last) {
            for (int i = 0; i < count; i++) {
                if (strcmp(s_state.rooms[i].room_name, last_room) == 0) {
                    chosen = i;
                    break;
                }
            }
        }
        s_state.active_room_idx = chosen;
        ESP_LOGI(TAG, "Discovered %d Sonos room(s), selected [%d] %s (%s)",
                 count, chosen, s_state.rooms[chosen].room_name, s_state.rooms[chosen].ip);
    } else {
        ESP_LOGW(TAG, "Sonos discovery found no rooms (%s)", esp_err_to_name(err));
    }
    s_state.state_version++;
    xSemaphoreGive(s_mutex);
}

static void worker_do_load_favorites(const sonos_room_t *room)
{
    const char *target_ip = (room && room->coordinator_ip[0] != '\0')
                                ? room->coordinator_ip
                                : (room ? room->ip : "");
    if (target_ip[0] == '\0') {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state.fav_loading = false;
        s_state.state_version++;
        xSemaphoreGive(s_mutex);
        return;
    }

    sonos_favorite_t *buf = calloc(MAX_SONOS_FAVORITES, sizeof(sonos_favorite_t));
    if (buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate favorites buffer");
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state.fav_loading = false;
        s_state.state_version++;
        xSemaphoreGive(s_mutex);
        return;
    }

    int count = 0;
    esp_err_t err = sonos_get_favorites(target_ip, buf, MAX_SONOS_FAVORITES, &count);

    if (err == ESP_OK && count > 1) {
        if (count > MAX_SONOS_FAVORITES) {
            count = MAX_SONOS_FAVORITES;
        }
        qsort(buf, (size_t)count, sizeof(sonos_favorite_t), compare_favorites_asc);
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.fav_loading = false;
    if (err == ESP_OK) {
        if (count > MAX_SONOS_FAVORITES) {
            count = MAX_SONOS_FAVORITES;
        }
        if (count > 0) {
            memcpy(s_state.favorites, buf, (size_t)count * sizeof(sonos_favorite_t));
        }
        s_state.fav_count = count;
        s_state.fav_loaded = true;
        ESP_LOGI(TAG, "Loaded %d Sonos favorite(s)", s_state.fav_count);
    } else {
        ESP_LOGW(TAG, "sonos_get_favorites failed: %s", esp_err_to_name(err));
    }
    s_state.state_version++;
    xSemaphoreGive(s_mutex);

    free(buf);
}

static void worker_do_poll(void)
{
    sonos_room_t room;
    bool group_vol = false;
    bool have_room = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
        room = s_state.rooms[s_state.active_room_idx];
        group_vol = s_state.group_vol;
        have_room = true;
    }
    xSemaphoreGive(s_mutex);

    if (!have_room || !wifi_mgr_is_connected()) {
        return;
    }

    sonos_now_playing_t np;
    memset(&np, 0, sizeof(np));
    esp_err_t err = sonos_get_now_playing(&room, group_vol, &np);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Poll failed for %s: %s", room.room_name, esp_err_to_name(err));
        return;
    }

    int64_t t_ms = now_ms();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int saved_vol = s_state.display_volume;
    bool hold_vol = s_vol_dirty || ((t_ms - s_vol_optimistic_ms) < VOL_POLL_HOLDOFF_MS);

    s_state.now_playing = np;
    if (hold_vol) {
        s_state.now_playing.volume = saved_vol;
        s_state.display_volume = saved_vol;
    } else {
        s_state.display_volume = np.volume;
    }
    s_state.state_version++;
    xSemaphoreGive(s_mutex);

    sync_artwork_for_now_playing(&np);
}

static void worker_flush_debounced_volume(void)
{
    bool do_send = false;
    int vol = 0;
    sonos_room_t room;
    bool group_vol = false;
    memset(&room, 0, sizeof(room));

    int64_t t_ms = now_ms();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_vol_dirty && (t_ms - s_vol_last_change_ms) >= VOL_DEBOUNCE_MS) {
        s_vol_dirty = false;
        vol = s_pending_vol;
        if (s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
            room = s_state.rooms[s_state.active_room_idx];
            group_vol = s_state.group_vol;
            do_send = true;
        }
    }
    xSemaphoreGive(s_mutex);

    if (do_send && wifi_mgr_is_connected() && room.ip[0] != '\0') {
        esp_err_t err = sonos_set_volume(&room, group_vol, vol);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "sonos_set_volume(%d) failed: %s", vol, esp_err_to_name(err));
        }
    }
}

static void sonos_worker_task(void *arg)
{
    (void)arg;
    int64_t last_poll_ms = 0;
    int64_t last_discover_ms = 0;
    int64_t last_net_ms = 0;
    bool initial_discover_done = false;
    bool ac_monitor_started = false;

    while (1) {
        int64_t t_ms = now_ms();
        bool wifi_up = wifi_mgr_is_connected();

        /* Periodic network status snapshot refresh */
        if ((t_ms - last_net_ms) >= WIFI_STATUS_REFRESH_MS) {
            last_net_ms = t_ms;
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            refresh_network_status_locked();
            xSemaphoreGive(s_mutex);
        }

        /* Start background ECHONET Lite AC monitor once Wi-Fi IP is ready */
        if (wifi_up && !ac_monitor_started) {
            ac_monitor_started = true;
            matter_controller_start_ac_monitor();
        }

        /* Auto-discover once Wi-Fi connects (or retry periodically if 0 rooms) */
        if (wifi_up && !wifi_portal_is_running()) {
            int count = 0;
            bool fav_loaded = false;
            sonos_room_t active_room;
            memset(&active_room, 0, sizeof(active_room));

            xSemaphoreTake(s_mutex, portMAX_DELAY);
            count = s_state.room_count;
            fav_loaded = s_state.fav_loaded;
            if (s_state.active_room_idx >= 0 && s_state.active_room_idx < count) {
                active_room = s_state.rooms[s_state.active_room_idx];
            }
            xSemaphoreGive(s_mutex);

            if (!initial_discover_done || (count == 0 && (t_ms - last_discover_ms) >= SONOS_REDISCOVER_MS)) {
                initial_discover_done = true;
                last_discover_ms = t_ms;
                worker_do_discover();
                worker_do_poll();
                last_poll_ms = now_ms();

                /* Preload Sonos Favorites in background after first discovery */
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                count = s_state.room_count;
                fav_loaded = s_state.fav_loaded;
                if (s_state.active_room_idx >= 0 && s_state.active_room_idx < count) {
                    active_room = s_state.rooms[s_state.active_room_idx];
                }
                xSemaphoreGive(s_mutex);

                if (count > 0 && !fav_loaded) {
                    worker_do_load_favorites(&active_room);
                }
            }
        }

        /* Flush debounced optimistic volume if 120ms elapsed */
        worker_flush_debounced_volume();

        /* Use a shorter queue wait while volume debounce is active */
        bool vol_dirty_now = false;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        vol_dirty_now = s_vol_dirty;
        xSemaphoreGive(s_mutex);

        sonos_cmd_t cmd;
        bool need_poll = false;
        TickType_t wait_ticks = pdMS_TO_TICKS(vol_dirty_now ? 30 : 200);
        if (xQueueReceive(s_cmd_queue, &cmd, wait_ticks) == pdTRUE) {
            if (cmd.type == SONOS_CMD_WIFI_RECONFIGURED) {
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                refresh_network_status_locked();
                xSemaphoreGive(s_mutex);

                if (wifi_mgr_is_connected()) {
                    ac_monitor_started = true;
                    matter_controller_start_ac_monitor();
                    last_discover_ms = now_ms();
                    worker_do_discover();
                    worker_do_poll();
                    last_poll_ms = now_ms();

                    sonos_room_t active_room;
                    bool has_room = false;
                    xSemaphoreTake(s_mutex, portMAX_DELAY);
                    if (s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
                        active_room = s_state.rooms[s_state.active_room_idx];
                        has_room = true;
                    }
                    xSemaphoreGive(s_mutex);
                    if (has_room) {
                        worker_do_load_favorites(&active_room);
                    }
                }
                free(cmd.fav);
                continue;
            }

            if (!wifi_mgr_is_connected()) {
                ESP_LOGW(TAG, "Ignoring Sonos cmd %d while Wi-Fi offline", (int)cmd.type);
                if (cmd.type == SONOS_CMD_LOAD_FAVORITES) {
                    xSemaphoreTake(s_mutex, portMAX_DELAY);
                    s_state.fav_loading = false;
                    s_state.state_version++;
                    xSemaphoreGive(s_mutex);
                }
                free(cmd.fav);
                continue;
            }

            switch (cmd.type) {
            case SONOS_CMD_DISCOVER:
                last_discover_ms = now_ms();
                worker_do_discover();
                need_poll = true;
                break;

            case SONOS_CMD_POLL_NOW:
                need_poll = true;
                break;

            case SONOS_CMD_SET_VOLUME:
                if (cmd.room.ip[0] != '\0') {
                    esp_err_t err = sonos_set_volume(&cmd.room, cmd.group_vol, cmd.value);
                    if (err != ESP_OK) {
                        ESP_LOGW(TAG, "sonos_set_volume(%d) failed: %s", cmd.value, esp_err_to_name(err));
                    }
                }
                break;

            case SONOS_CMD_SET_MUTE:
                if (cmd.room.ip[0] != '\0') {
                    esp_err_t err = sonos_set_mute(&cmd.room, cmd.group_vol, cmd.value != 0);
                    if (err != ESP_OK) {
                        ESP_LOGW(TAG, "sonos_set_mute(%d) failed: %s", cmd.value, esp_err_to_name(err));
                    }
                    need_poll = true;
                }
                break;

            case SONOS_CMD_PLAY:
                if (cmd.room.coordinator_ip[0] != '\0') {
                    (void)sonos_play(cmd.room.coordinator_ip);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    need_poll = true;
                }
                break;

            case SONOS_CMD_PAUSE:
                if (cmd.room.coordinator_ip[0] != '\0') {
                    (void)sonos_pause(cmd.room.coordinator_ip);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    need_poll = true;
                }
                break;

            case SONOS_CMD_NEXT:
                if (cmd.room.coordinator_ip[0] != '\0') {
                    (void)sonos_next(cmd.room.coordinator_ip);
                    vTaskDelay(pdMS_TO_TICKS(200));
                    need_poll = true;
                }
                break;

            case SONOS_CMD_PREVIOUS:
                if (cmd.room.coordinator_ip[0] != '\0') {
                    (void)sonos_previous(cmd.room.coordinator_ip);
                    vTaskDelay(pdMS_TO_TICKS(200));
                    need_poll = true;
                }
                break;

            case SONOS_CMD_LOAD_FAVORITES:
                worker_do_load_favorites(&cmd.room);
                break;

            case SONOS_CMD_PLAY_FAVORITE:
                if (cmd.fav != NULL && cmd.room.coordinator_ip[0] != '\0') {
                    esp_err_t err = sonos_play_favorite(&cmd.room, cmd.fav, cmd.shuffle);
                    if (err != ESP_OK) {
                        ESP_LOGW(TAG, "sonos_play_favorite('%s') failed: %s",
                                 cmd.fav->title, esp_err_to_name(err));
                        set_toast("Failed to play favorite");
                    }
                    vTaskDelay(pdMS_TO_TICKS(300));
                    need_poll = true;
                }
                break;

            case SONOS_CMD_WIFI_RECONFIGURED:
                break;
            }

            free(cmd.fav);
        }

        /* Flush volume again after handling queue item */
        worker_flush_debounced_volume();

        t_ms = now_ms();
        if (wifi_mgr_is_connected() && !wifi_portal_is_running() &&
            (need_poll || (t_ms - last_poll_ms) >= SONOS_POLL_INTERVAL_MS)) {
            worker_do_poll();
            last_poll_ms = now_ms();
        }
    }
}

/* -------------------------------------------------------------------------
 * Public UI-Agnostic Controller API
 * ------------------------------------------------------------------------- */

esp_err_t app_controller_start(void)
{
    if (s_worker_task != NULL) {
        return ESP_OK;
    }

    memset(&s_state, 0, sizeof(s_state));
    s_state.active_room_idx = -1;
    s_state.group_vol = app_config_get_group_vol_mode();
    s_state.shuffle = app_config_get_shuffle();
    snprintf(s_state.ip, sizeof(s_state.ip), "0.0.0.0");
    s_state.rssi = -127;
    if (app_config_get_last_favorite(s_state.last_fav, sizeof(s_state.last_fav)) != ESP_OK) {
        s_state.last_fav[0] = '\0';
    }
    s_state.state_version = 1;

    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_cmd_queue = xQueueCreate(CMD_QUEUE_LEN, sizeof(sonos_cmd_t));
    if (s_cmd_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    refresh_network_status_locked();
    xSemaphoreGive(s_mutex);

    if (xTaskCreate(sonos_worker_task, "sonos_worker", SONOS_WORKER_STACK_SZ,
                    NULL, SONOS_WORKER_PRIO, &s_worker_task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create sonos_worker task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "App controller backend started (group_vol=%d, shuffle=%d)",
             (int)s_state.group_vol, (int)s_state.shuffle);
    return ESP_OK;
}

void app_controller_get_snapshot(app_state_snapshot_t *out)
{
    if (!out || !s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memcpy(out, &s_state, sizeof(app_state_snapshot_t));
    xSemaphoreGive(s_mutex);
}

void app_controller_cmd_play_pause(void)
{
    if (!s_mutex) return;

    sonos_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    bool valid = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
        cmd.room = s_state.rooms[s_state.active_room_idx];
        cmd.group_vol = s_state.group_vol;
        if (s_state.now_playing.state == SONOS_STATE_PLAYING) {
            cmd.type = SONOS_CMD_PAUSE;
            s_state.now_playing.state = SONOS_STATE_PAUSED;
        } else {
            cmd.type = SONOS_CMD_PLAY;
            s_state.now_playing.state = SONOS_STATE_PLAYING;
        }
        s_state.state_version++;
        valid = true;
    }
    xSemaphoreGive(s_mutex);

    if (valid) {
        enqueue_cmd(&cmd);
    }
}

void app_controller_cmd_next(void)
{
    enqueue_simple_cmd(SONOS_CMD_NEXT);
}

void app_controller_cmd_prev(void)
{
    enqueue_simple_cmd(SONOS_CMD_PREVIOUS);
}

void app_controller_cmd_set_volume(int vol)
{
    if (!s_mutex) return;
    int clamped = clamp_int(vol, 0, 100);
    int64_t t_ms = now_ms();

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
        s_state.display_volume = clamped;
        s_state.now_playing.volume = clamped;
        s_pending_vol = clamped;
        s_vol_dirty = true;
        s_vol_last_change_ms = t_ms;
        s_vol_optimistic_ms = t_ms;
        s_state.state_version++;
    }
    xSemaphoreGive(s_mutex);
}

void app_controller_cmd_step_volume(int delta)
{
    if (!s_mutex) return;
    int cur = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    cur = s_state.display_volume;
    xSemaphoreGive(s_mutex);

    app_controller_cmd_set_volume(cur + delta);
}

void app_controller_cmd_toggle_mute(void)
{
    if (!s_mutex) return;

    sonos_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    bool valid = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
        cmd.type = SONOS_CMD_SET_MUTE;
        cmd.room = s_state.rooms[s_state.active_room_idx];
        cmd.group_vol = s_state.group_vol;
        s_state.now_playing.muted = !s_state.now_playing.muted;
        cmd.value = s_state.now_playing.muted ? 1 : 0;
        s_state.state_version++;
        valid = true;
    }
    xSemaphoreGive(s_mutex);

    if (valid) {
        enqueue_cmd(&cmd);
    }
}

void app_controller_cmd_select_room(int room_idx)
{
    if (!s_mutex) return;

    char chosen_name[APP_CONFIG_ROOM_MAX_LEN] = {0};
    bool valid = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (room_idx >= 0 && room_idx < s_state.room_count) {
        s_state.active_room_idx = room_idx;
        snprintf(chosen_name, sizeof(chosen_name), "%s", s_state.rooms[room_idx].room_name);
        /* Reset artwork tracking so newly selected room triggers artwork refresh */
        s_last_art_active = false;
        s_last_art_artist[0] = '\0';
        s_last_art_title[0] = '\0';
        s_last_art_uri[0] = '\0';
        s_state.state_version++;
        valid = true;
    }
    xSemaphoreGive(s_mutex);

    if (valid) {
        (void)app_config_set_last_room(chosen_name);
        enqueue_simple_cmd(SONOS_CMD_POLL_NOW);
    }
}

void app_controller_cmd_rescan_rooms(void)
{
    enqueue_simple_cmd(SONOS_CMD_DISCOVER);
}

void app_controller_cmd_refresh_favorites(void)
{
    if (!s_mutex) return;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.fav_loading = true;
    s_state.state_version++;
    xSemaphoreGive(s_mutex);

    enqueue_simple_cmd(SONOS_CMD_LOAD_FAVORITES);
}

void app_controller_cmd_play_favorite(int fav_idx)
{
    if (!s_mutex) return;

    sonos_favorite_t *copy = malloc(sizeof(sonos_favorite_t));
    if (copy == NULL) {
        ESP_LOGE(TAG, "OOM copying favorite");
        return;
    }

    sonos_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = SONOS_CMD_PLAY_FAVORITE;
    cmd.fav = copy;

    bool valid = false;
    char fav_title[96] = {0};

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (fav_idx >= 0 && fav_idx < s_state.fav_count &&
        s_state.active_room_idx >= 0 && s_state.active_room_idx < s_state.room_count) {
        *copy = s_state.favorites[fav_idx];
        cmd.room = s_state.rooms[s_state.active_room_idx];
        cmd.group_vol = s_state.group_vol;
        cmd.shuffle = s_state.shuffle;
        snprintf(s_state.last_fav, sizeof(s_state.last_fav), "%s", copy->title);
        snprintf(fav_title, sizeof(fav_title), "%s", copy->title);
        char toast[64];
        snprintf(toast, sizeof(toast), "Playing: %.50s", copy->title);
        set_toast_locked(toast);
        valid = true;
    }
    xSemaphoreGive(s_mutex);

    if (valid) {
        (void)app_config_set_last_favorite(fav_title);
        enqueue_cmd(&cmd);
    } else {
        free(copy);
    }
}

void app_controller_cmd_set_group_vol(bool group_vol)
{
    if (!s_mutex) return;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.group_vol = group_vol;
    s_state.state_version++;
    xSemaphoreGive(s_mutex);

    (void)app_config_set_group_vol_mode(group_vol);
    enqueue_simple_cmd(SONOS_CMD_POLL_NOW);
}

void app_controller_cmd_set_shuffle(bool shuffle)
{
    if (!s_mutex) return;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.shuffle = shuffle;
    s_state.state_version++;
    xSemaphoreGive(s_mutex);

    (void)app_config_set_shuffle(shuffle);
}

esp_err_t app_controller_cmd_plug(matter_plug_slot_t slot, matter_plug_cmd_t cmd)
{
    /* Layer 2 Safety Guard: Node 1 (Mac Pro) is STRICTLY OFF->ON ONE-WAY ONLY */
    if (slot == MATTER_PLUG_NODE1_MACPRO && cmd != MATTER_PLUG_CMD_ON) {
        ESP_LOGE(TAG, "SAFETY BLOCK [Layer 2]: Node 1 (Mac Pro) strictly forbids cmd=%d (ON only)",
                 (int)cmd);
        set_toast("Blocked: Node 1 ON only");
        return ESP_ERR_NOT_ALLOWED;
    }

    if (slot < 0 || slot >= MATTER_PLUG_SLOT_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = matter_controller_send_plug_cmd(slot, cmd);
    if (err == ESP_ERR_INVALID_STATE) {
        set_toast(slot == MATTER_PLUG_NODE1_MACPRO ? "Node 1 not paired" : "Node 2 not paired");
    } else if (err == ESP_ERR_NOT_ALLOWED) {
        set_toast("Blocked: Node 1 ON only");
    } else if (err != ESP_OK) {
        set_toast("Smart plug command failed");
    }
    return err;
}

void app_controller_notify_wifi_reconfigured(void)
{
    enqueue_simple_cmd(SONOS_CMD_WIFI_RECONFIGURED);
}
