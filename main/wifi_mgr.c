#include "wifi_mgr.h"
#include "app_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"

static const char *TAG = "wifi_mgr";

#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_AUTH_FAIL_BIT  BIT1
#define WIFI_CONN_FAIL_BIT  BIT2
#define RECONNECT_MIN_MS    1000
#define RECONNECT_MAX_MS    10000

static EventGroupHandle_t s_wifi_events = NULL;
static SemaphoreHandle_t s_op_mutex = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static bool s_initialized = false;
static bool s_connected = false;
static bool s_has_target_creds = false;
static bool s_suppress_reconnect = false;
static bool s_live_connect_active = false;
static wifi_mgr_state_t s_state = WIFI_MGR_STATE_IDLE;
static uint8_t s_last_disc_reason = 0;
static char s_ip_str[16] = "0.0.0.0";
static char s_cur_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
static uint32_t s_backoff_ms = RECONNECT_MIN_MS;

static bool is_auth_failure_reason(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_INVALID_PMKID:
    case WIFI_REASON_AKMP_INVALID:
    case WIFI_REASON_PAIRWISE_CIPHER_INVALID:
    case WIFI_REASON_GROUP_CIPHER_INVALID:
        return true;
    default:
        return false;
    }
}

static void apply_sta_config_struct(wifi_config_t *wifi_cfg, const char *ssid, const char *pass)
{
    memset(wifi_cfg, 0, sizeof(*wifi_cfg));
    strlcpy((char *)wifi_cfg->sta.ssid, ssid ? ssid : "", sizeof(wifi_cfg->sta.ssid));
    strlcpy((char *)wifi_cfg->sta.password, pass ? pass : "", sizeof(wifi_cfg->sta.password));
    wifi_cfg->sta.threshold.authmode = (pass && pass[0] != '\0') ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
    wifi_cfg->sta.pmf_cfg.capable = true;
    wifi_cfg->sta.pmf_cfg.required = false;
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    bool should_connect = false;
    portENTER_CRITICAL(&s_lock);
    should_connect = s_initialized && s_has_target_creds && !s_suppress_reconnect && !s_connected;
    if (should_connect) {
        s_state = WIFI_MGR_STATE_CONNECTING;
    }
    portEXIT_CRITICAL(&s_lock);

    if (!should_connect) {
        return;
    }

    ESP_LOGI(TAG, "Attempting Wi-Fi reconnect...");
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(TAG, "esp_wifi_connect returned %s", esp_err_to_name(err));
    }
}

static bool s_sntp_started = false;

static void on_sntp_synced(struct timeval *tv)
{
    (void)tv;
    time_t now = 0;
    struct tm tm_now;
    time(&now);
    localtime_r(&now, &tm_now);
    char buf[40];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &tm_now);
    ESP_LOGI(TAG, "SNTP time synced: %s", buf);
}

static void start_sntp_once(void)
{
    if (s_sntp_started) {
        if (time(NULL) < 1577836800LL) {
            esp_sntp_restart();
        }
        return;
    }
    s_sntp_started = true;
    setenv("TZ", "JST-9", 1);
    tzset();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.nict.jp");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_setservername(2, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(on_sntp_synced);
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP started (TZ=JST-9, ntp.nict.jp / time.google.com / pool.ntp.org)");
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        bool should_connect = false;
        portENTER_CRITICAL(&s_lock);
        should_connect = s_has_target_creds && !s_suppress_reconnect;
        if (should_connect) {
            s_state = WIFI_MGR_STATE_CONNECTING;
        }
        portEXIT_CRITICAL(&s_lock);

        if (should_connect) {
            ESP_LOGI(TAG, "Wi-Fi STA started, connecting...");
            esp_wifi_connect();
        } else {
            ESP_LOGI(TAG, "Wi-Fi STA started in idle mode (ready for AP scan)");
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        uint8_t reason = disc ? disc->reason : 0;
        bool auth_fail = is_auth_failure_reason(reason);

        bool suppress = false;
        bool live_active = false;
        bool has_creds = false;
        portENTER_CRITICAL(&s_lock);
        s_connected = false;
        s_last_disc_reason = reason;
        strlcpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
        suppress = s_suppress_reconnect;
        live_active = s_live_connect_active;
        has_creds = s_has_target_creds;
        if (live_active) {
            s_state = auth_fail ? WIFI_MGR_STATE_AUTH_FAILED : WIFI_MGR_STATE_CONNECT_FAILED;
        } else if (has_creds && !suppress) {
            s_state = auth_fail ? WIFI_MGR_STATE_AUTH_FAILED : WIFI_MGR_STATE_CONNECTING;
        } else if (s_state != WIFI_MGR_STATE_SCANNING) {
            s_state = WIFI_MGR_STATE_IDLE;
        }
        portEXIT_CRITICAL(&s_lock);

        if (s_wifi_events) {
            xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
            if (live_active) {
                xEventGroupSetBits(s_wifi_events, auth_fail ? WIFI_AUTH_FAIL_BIT : WIFI_CONN_FAIL_BIT);
            }
        }

        if (s_initialized && has_creds && !suppress && s_reconnect_timer) {
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u), retrying in %lu ms",
                     (unsigned)reason, (unsigned long)s_backoff_ms);
            esp_timer_stop(s_reconnect_timer);
            esp_timer_start_once(s_reconnect_timer, (uint64_t)s_backoff_ms * 1000ULL);

            if (s_backoff_ms < RECONNECT_MAX_MS) {
                s_backoff_ms *= 2;
                if (s_backoff_ms > RECONNECT_MAX_MS) {
                    s_backoff_ms = RECONNECT_MAX_MS;
                }
            }
        } else {
            ESP_LOGI(TAG, "Wi-Fi disconnected (reason=%u, suppress=%d)", (unsigned)reason, suppress);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

        char ip_buf[16];
        snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&event->ip_info.ip));

        wifi_ap_record_t ap_info;
        char connected_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            strlcpy(connected_ssid, (const char *)ap_info.ssid, sizeof(connected_ssid));
        }

        portENTER_CRITICAL(&s_lock);
        s_connected = true;
        s_state = WIFI_MGR_STATE_CONNECTED;
        s_last_disc_reason = 0;
        strlcpy(s_ip_str, ip_buf, sizeof(s_ip_str));
        if (connected_ssid[0] != '\0') {
            strlcpy(s_cur_ssid, connected_ssid, sizeof(s_cur_ssid));
        }
        portEXIT_CRITICAL(&s_lock);

        s_backoff_ms = RECONNECT_MIN_MS;
        if (s_reconnect_timer) {
            esp_timer_stop(s_reconnect_timer);
        }

        ESP_LOGI(TAG, "Got IP: %s (SSID='%s')", ip_buf, s_cur_ssid);
        start_sntp_once();
        if (s_wifi_events) {
            xEventGroupClearBits(s_wifi_events, WIFI_AUTH_FAIL_BIT | WIFI_CONN_FAIL_BIT);
            xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        }
    }
}

esp_err_t wifi_mgr_init(void)
{
    if (s_initialized) {
        return s_has_target_creds ? ESP_OK : ESP_ERR_NOT_FOUND;
    }

    s_wifi_events = xEventGroupCreate();
    s_op_mutex = xSemaphoreCreateMutex();
    if (!s_wifi_events || !s_op_mutex) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    /* esp_matter::start() may have already created WIFI_STA_DEF and initialized Wi-Fi */
    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta_netif) {
        sta_netif = esp_netif_create_default_wifi_sta();
    }

    wifi_mode_t cur_mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&cur_mode) == ESP_ERR_WIFI_NOT_INIT) {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&cfg);
        if (err != ESP_OK) {
            return err;
        }
    }

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconn",
    };
    err = esp_timer_create(&timer_args, &s_reconnect_timer);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) {
        return err;
    }

    char ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
    char pass[APP_CONFIG_PASS_MAX_LEN] = {0};
    app_config_get_wifi(ssid, sizeof(ssid), pass, sizeof(pass));

    if (ssid[0] == '\0') {
        /* Always bring up WIFI_MODE_STA so on-device AP scan works immediately on first boot */
        portENTER_CRITICAL(&s_lock);
        s_has_target_creds = false;
        s_state = WIFI_MGR_STATE_IDLE;
        s_cur_ssid[0] = '\0';
        portEXIT_CRITICAL(&s_lock);

        err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err != ESP_OK) {
            return err;
        }
        err = esp_wifi_start();
        if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
            return err;
        }
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        esp_wifi_set_max_tx_power(56); /* 14 dBm */

        s_initialized = true;
        ESP_LOGW(TAG, "No Wi-Fi SSID configured; STA started in idle mode for standalone scan");
        return ESP_ERR_NOT_FOUND;
    }

    portENTER_CRITICAL(&s_lock);
    s_has_target_creds = true;
    strlcpy(s_cur_ssid, ssid, sizeof(s_cur_ssid));
    s_state = WIFI_MGR_STATE_CONNECTING;
    portEXIT_CRITICAL(&s_lock);

    /* If Matter/Wi-Fi stack already connected to the same SSID, sync IP state directly */
    wifi_config_t cur_cfg = {0};
    bool same_cfg = (esp_wifi_get_config(WIFI_IF_STA, &cur_cfg) == ESP_OK &&
                     strncmp((const char *)cur_cfg.sta.ssid, ssid, sizeof(cur_cfg.sta.ssid)) == 0 &&
                     strncmp((const char *)cur_cfg.sta.password, pass, sizeof(cur_cfg.sta.password)) == 0);

    if (!same_cfg) {
        esp_wifi_stop();

        wifi_config_t wifi_cfg;
        apply_sta_config_struct(&wifi_cfg, ssid, pass);

        err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err != ESP_OK) {
            return err;
        }

        err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
        if (err != ESP_OK) {
            return err;
        }
    }

    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
        return err;
    }

    /* Use MIN_MODEM power save for Wi-Fi + BLE (Matter NimBLE) coexistence */
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    /* Cap Wi-Fi TX power to 14 dBm (56 * 0.25 dBm) to reduce peak current spikes */
    esp_err_t tx_err = esp_wifi_set_max_tx_power(56);
    if (tx_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_max_tx_power(56) failed: %s", esp_err_to_name(tx_err));
    }

    if (sta_netif) {
        esp_netif_ip_info_t ip_info = {0};
        if (esp_netif_get_ip_info(sta_netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
            char ip_buf[16];
            snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&ip_info.ip));
            portENTER_CRITICAL(&s_lock);
            s_connected = true;
            s_state = WIFI_MGR_STATE_CONNECTED;
            strlcpy(s_ip_str, ip_buf, sizeof(s_ip_str));
            portEXIT_CRITICAL(&s_lock);
            xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
            ESP_LOGI(TAG, "Wi-Fi already connected, IP: %s", ip_buf);
            start_sntp_once();
        } else {
            wifi_ap_record_t ap_info;
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                ESP_LOGI(TAG, "Wi-Fi STA already associated with AP (waiting for DHCP)");
            } else {
                esp_err_t conn_err = esp_wifi_connect();
                if (conn_err != ESP_OK && conn_err != ESP_ERR_WIFI_CONN && conn_err != ESP_ERR_WIFI_STATE) {
                    ESP_LOGW(TAG, "esp_wifi_connect returned %s", esp_err_to_name(conn_err));
                }
            }
        }
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Wi-Fi manager initialized for SSID '%s'", ssid);
    return ESP_OK;
}

esp_err_t wifi_mgr_wait_connected(uint32_t timeout_ms)
{
    if (!s_wifi_events) {
        return ESP_ERR_INVALID_STATE;
    }
    if (wifi_mgr_is_connected()) {
        return ESP_OK;
    }

    EventBits_t bits = xEventGroupWaitBits(s_wifi_events,
                                           WIFI_CONNECTED_BIT,
                                           pdFALSE,
                                           pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & WIFI_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool wifi_mgr_is_connected(void)
{
    bool connected;
    portENTER_CRITICAL(&s_lock);
    connected = s_connected;
    portEXIT_CRITICAL(&s_lock);
    return connected;
}

wifi_mgr_state_t wifi_mgr_get_state(void)
{
    wifi_mgr_state_t st;
    portENTER_CRITICAL(&s_lock);
    st = s_state;
    portEXIT_CRITICAL(&s_lock);
    return st;
}

uint8_t wifi_mgr_get_last_disconnect_reason(void)
{
    uint8_t r;
    portENTER_CRITICAL(&s_lock);
    r = s_last_disc_reason;
    portEXIT_CRITICAL(&s_lock);
    return r;
}

esp_err_t wifi_mgr_get_ip_str(char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_lock);
    strlcpy(buf, s_ip_str, buf_len);
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t wifi_mgr_get_ssid(char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_lock);
    strlcpy(buf, s_cur_ssid, buf_len);
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t wifi_mgr_get_mac(char *buf, size_t buf_len)
{
    if (!buf || buf_len < 18) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t mac[6] = {0};
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) {
        strlcpy(buf, "00:00:00:00:00:00", buf_len);
        return err;
    }
    snprintf(buf, buf_len, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return ESP_OK;
}

int wifi_mgr_get_rssi(void)
{
    if (!wifi_mgr_is_connected()) {
        return -127;
    }

    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return (int)ap_info.rssi;
    }
    return -127;
}

static int cmp_ap_rssi_desc(const void *a, const void *b)
{
    const wifi_mgr_ap_info_t *pa = (const wifi_mgr_ap_info_t *)a;
    const wifi_mgr_ap_info_t *pb = (const wifi_mgr_ap_info_t *)b;
    if (pb->rssi != pa->rssi) {
        return (int)pb->rssi - (int)pa->rssi;
    }
    return strcmp(pa->ssid, pb->ssid);
}

esp_err_t wifi_mgr_scan_sync(wifi_mgr_ap_info_t *out_aps, size_t max_aps, size_t *out_count)
{
    if (!out_aps || max_aps == 0 || !out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    if (!s_initialized || !s_op_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_op_mutex, pdMS_TO_TICKS(20000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    bool was_connected = wifi_mgr_is_connected();
    bool paused_reconnect = false;
    wifi_mgr_state_t prev_state = wifi_mgr_get_state();

    /* Only pause reconnect / disconnect if NOT already connected (mid-connecting) */
    if (!was_connected) {
        portENTER_CRITICAL(&s_lock);
        s_suppress_reconnect = true;
        paused_reconnect = s_has_target_creds;
        portEXIT_CRITICAL(&s_lock);

        if (s_reconnect_timer) {
            esp_timer_stop(s_reconnect_timer);
        }
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    portENTER_CRITICAL(&s_lock);
    s_state = WIFI_MGR_STATE_SCANNING;
    portEXIT_CRITICAL(&s_lock);

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err == ESP_ERR_WIFI_STATE && !was_connected) {
        /* Retry once after a brief pause if STA was still winding down */
        vTaskDelay(pdMS_TO_TICKS(250));
        err = esp_wifi_scan_start(&scan_cfg, true);
    }

    if (err == ESP_OK) {
        uint16_t ap_num = 0;
        esp_wifi_scan_get_ap_num(&ap_num);
        if (ap_num > 48) {
            ap_num = 48;
        }
        if (ap_num > 0) {
            wifi_ap_record_t *recs = malloc(sizeof(wifi_ap_record_t) * ap_num);
            if (recs) {
                if (esp_wifi_scan_get_ap_records(&ap_num, recs) == ESP_OK) {
                    size_t unique = 0;
                    for (uint16_t i = 0; i < ap_num; i++) {
                        const char *ssid = (const char *)recs[i].ssid;
                        if (ssid[0] == '\0') {
                            continue;
                        }
                        /* Deduplicate SSIDs, keeping strongest RSSI */
                        bool dup = false;
                        for (size_t j = 0; j < unique; j++) {
                            if (strcmp(out_aps[j].ssid, ssid) == 0) {
                                if (recs[i].rssi > out_aps[j].rssi) {
                                    out_aps[j].rssi = recs[i].rssi;
                                    out_aps[j].authmode = (uint8_t)recs[i].authmode;
                                    out_aps[j].secure = (recs[i].authmode != WIFI_AUTH_OPEN);
                                }
                                dup = true;
                                break;
                            }
                        }
                        if (!dup && unique < max_aps) {
                            strlcpy(out_aps[unique].ssid, ssid, sizeof(out_aps[unique].ssid));
                            out_aps[unique].rssi = recs[i].rssi;
                            out_aps[unique].authmode = (uint8_t)recs[i].authmode;
                            out_aps[unique].secure = (recs[i].authmode != WIFI_AUTH_OPEN);
                            unique++;
                        }
                    }
                    if (unique > 1) {
                        qsort(out_aps, unique, sizeof(wifi_mgr_ap_info_t), cmp_ap_rssi_desc);
                    }
                    *out_count = unique;
                }
                free(recs);
            } else {
                err = ESP_ERR_NO_MEM;
            }
        }
    } else {
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
    }

    portENTER_CRITICAL(&s_lock);
    s_suppress_reconnect = false;
    if (s_connected) {
        s_state = WIFI_MGR_STATE_CONNECTED;
    } else if (paused_reconnect) {
        s_state = WIFI_MGR_STATE_CONNECTING;
    } else {
        s_state = (prev_state == WIFI_MGR_STATE_SCANNING) ? WIFI_MGR_STATE_IDLE : prev_state;
    }
    portEXIT_CRITICAL(&s_lock);

    if (paused_reconnect && !wifi_mgr_is_connected()) {
        esp_wifi_connect();
    }

    xSemaphoreGive(s_op_mutex);
    ESP_LOGI(TAG, "Wi-Fi scan complete: %u unique APs (err=%s)",
             (unsigned)*out_count, esp_err_to_name(err));
    return err;
}

esp_err_t wifi_mgr_connect_live(const char *ssid, const char *pass,
                                bool persist_on_success, uint32_t timeout_ms)
{
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized || !s_op_mutex || !s_wifi_events) {
        return ESP_ERR_INVALID_STATE;
    }
    if (timeout_ms == 0) {
        timeout_ms = 15000;
    }

    if (xSemaphoreTake(s_op_mutex, pdMS_TO_TICKS(25000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    /* Snapshot previous credentials for rollback if the new connection fails */
    char prev_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
    char prev_pass[APP_CONFIG_PASS_MAX_LEN] = {0};
    app_config_get_wifi(prev_ssid, sizeof(prev_ssid), prev_pass, sizeof(prev_pass));
    bool had_prev = (prev_ssid[0] != '\0');
    bool auth_failed = false;

    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
    }

    portENTER_CRITICAL(&s_lock);
    s_suppress_reconnect = true;
    s_live_connect_active = false;
    portEXIT_CRITICAL(&s_lock);

    /* Disconnect cleanly before applying the new STA config */
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(150));

    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_AUTH_FAIL_BIT | WIFI_CONN_FAIL_BIT);

    wifi_config_t wifi_cfg;
    apply_sta_config_struct(&wifi_cfg, ssid, pass);

    wifi_mode_t mode = WIFI_MODE_STA;
    if (esp_wifi_get_mode(&mode) != ESP_OK || (mode != WIFI_MODE_STA && mode != WIFI_MODE_APSTA)) {
        esp_wifi_set_mode(WIFI_MODE_STA);
    }

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(err));
        goto fail_restore;
    }

    portENTER_CRITICAL(&s_lock);
    s_connected = false;
    s_has_target_creds = true;
    s_live_connect_active = true;
    s_state = WIFI_MGR_STATE_CONNECTING;
    s_last_disc_reason = 0;
    strlcpy(s_cur_ssid, ssid, sizeof(s_cur_ssid));
    strlcpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
    portEXIT_CRITICAL(&s_lock);

    ESP_LOGI(TAG, "Live connecting to SSID '%s' (timeout=%lu ms)...", ssid, (unsigned long)timeout_ms);
    err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGE(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
        goto fail_restore;
    }

    /* Wait for GOT_IP or failure; allow one retry on transient non-auth disconnect */
    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    int retries_left = 1;
    bool ok = false;

    while (true) {
        int64_t rem_ms = (deadline_us - esp_timer_get_time()) / 1000LL;
        if (rem_ms <= 0) {
            err = ESP_ERR_TIMEOUT;
            break;
        }

        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_events,
            WIFI_CONNECTED_BIT | WIFI_AUTH_FAIL_BIT | WIFI_CONN_FAIL_BIT,
            pdTRUE,
            pdFALSE,
            pdMS_TO_TICKS((uint32_t)rem_ms));

        if (bits & WIFI_CONNECTED_BIT) {
            ok = true;
            err = ESP_OK;
            break;
        }
        if (bits & WIFI_AUTH_FAIL_BIT) {
            auth_failed = true;
            err = ESP_FAIL;
            break;
        }
        if (bits & WIFI_CONN_FAIL_BIT) {
            if (retries_left > 0) {
                retries_left--;
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_wifi_connect();
                continue;
            }
            err = ESP_FAIL;
            break;
        }
        err = ESP_ERR_TIMEOUT;
        break;
    }

    if (ok) {
        if (persist_on_success) {
            app_config_set_wifi(ssid, pass ? pass : "");
        }
        portENTER_CRITICAL(&s_lock);
        s_live_connect_active = false;
        s_suppress_reconnect = false;
        s_state = WIFI_MGR_STATE_CONNECTED;
        portEXIT_CRITICAL(&s_lock);

        xSemaphoreGive(s_op_mutex);
        ESP_LOGI(TAG, "Live Wi-Fi connect succeeded for '%s'", ssid);
        return ESP_OK;
    }

fail_restore:
    ESP_LOGW(TAG, "Live Wi-Fi connect failed for '%s' (err=%s, auth_fail=%d, reason=%u)",
             ssid, esp_err_to_name(err), auth_failed, (unsigned)s_last_disc_reason);

    portENTER_CRITICAL(&s_lock);
    s_live_connect_active = false;
    s_state = auth_failed ? WIFI_MGR_STATE_AUTH_FAILED : WIFI_MGR_STATE_CONNECT_FAILED;
    portEXIT_CRITICAL(&s_lock);

    /* Roll back to prior working credentials if they existed and differ */
    if (had_prev && (strcmp(prev_ssid, ssid) != 0 || strcmp(prev_pass, pass ? pass : "") != 0)) {
        ESP_LOGI(TAG, "Restoring previous Wi-Fi credentials '%s'", prev_ssid);
        wifi_config_t old_cfg;
        apply_sta_config_struct(&old_cfg, prev_ssid, prev_pass);
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
        if (esp_wifi_set_config(WIFI_IF_STA, &old_cfg) == ESP_OK) {
            portENTER_CRITICAL(&s_lock);
            s_has_target_creds = true;
            s_suppress_reconnect = false;
            strlcpy(s_cur_ssid, prev_ssid, sizeof(s_cur_ssid));
            portEXIT_CRITICAL(&s_lock);
            esp_wifi_connect();
        }
    } else {
        portENTER_CRITICAL(&s_lock);
        s_has_target_creds = had_prev;
        s_suppress_reconnect = false;
        if (!had_prev) {
            s_cur_ssid[0] = '\0';
        }
        portEXIT_CRITICAL(&s_lock);
    }

    xSemaphoreGive(s_op_mutex);
    return err;
}
