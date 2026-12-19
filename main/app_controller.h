#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "matter_controller.h"
#include "sonos_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_SONOS_ROOMS     16
#define MAX_SONOS_FAVORITES 32

/**
 * @brief Thread-safe snapshot of application/Sonos/network state for LVGL UI.
 *
 * NOTE: sizeof(app_state_snapshot_t) is ~47 KB due to favorites[MAX_SONOS_FAVORITES].
 * Callers MUST allocate this struct as static (PSRAM BSS via linker.lf) or on the heap,
 * NEVER as a local variable on a FreeRTOS task stack!
 */
typedef struct {
    bool wifi_connected;
    char ip[16];
    int rssi;
    sonos_room_t rooms[MAX_SONOS_ROOMS];
    int room_count;
    int active_room_idx;
    sonos_now_playing_t now_playing;
    int display_volume;
    bool group_vol;
    bool shuffle;
    sonos_favorite_t favorites[MAX_SONOS_FAVORITES];
    int fav_count;
    bool fav_loading;
    bool fav_loaded;
    char last_fav[96];
    bool discovering;
    bool portal_active;
    char toast_msg[64];
    uint32_t toast_seq;
    uint32_t state_version;
} app_state_snapshot_t;

/**
 * @brief Start the UI-agnostic application controller backend (Sonos worker/poll task).
 */
esp_err_t app_controller_start(void);

/**
 * @brief Copy a consistent snapshot of the current controller state into *out.
 */
void app_controller_get_snapshot(app_state_snapshot_t *out);

/**
 * @brief Sonos playback & transport commands (non-blocking, queued to worker task).
 */
void app_controller_cmd_play_pause(void);
void app_controller_cmd_next(void);
void app_controller_cmd_prev(void);

/**
 * @brief Optimistic volume control with 120ms debounce and 1200ms poll holdoff.
 */
void app_controller_cmd_set_volume(int vol);
void app_controller_cmd_step_volume(int delta);
void app_controller_cmd_toggle_mute(void);

/**
 * @brief Room selection, discovery, and Sonos Favorites (FV:2) commands.
 */
void app_controller_cmd_select_room(int room_idx);
void app_controller_cmd_rescan_rooms(void);
void app_controller_cmd_refresh_favorites(void);
void app_controller_cmd_play_favorite(int fav_idx);

/**
 * @brief Persisted Sonos playback mode toggles.
 */
void app_controller_cmd_set_group_vol(bool group_vol);
void app_controller_cmd_set_shuffle(bool shuffle);

/**
 * @brief Dispatch a Matter smart plug command with Layer 2 safety guard.
 *
 * SAFETY GUARD:
 *   Strictly rejects any command other than MATTER_PLUG_CMD_ON for
 *   MATTER_PLUG_NODE1_MACPRO, returning ESP_ERR_NOT_ALLOWED.
 */
esp_err_t app_controller_cmd_plug(matter_plug_slot_t slot, matter_plug_cmd_t cmd);

/**
 * @brief Notify controller that Wi-Fi was reconfigured live from Settings UI
 *        (triggers immediate Sonos room rescan and ECHONET Lite AC monitor start).
 */
void app_controller_notify_wifi_reconfigured(void);

#ifdef __cplusplus
}
#endif
