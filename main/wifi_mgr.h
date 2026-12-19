#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_MGR_STATE_IDLE = 0,
    WIFI_MGR_STATE_SCANNING,
    WIFI_MGR_STATE_CONNECTING,
    WIFI_MGR_STATE_CONNECTED,
    WIFI_MGR_STATE_AUTH_FAILED,
    WIFI_MGR_STATE_CONNECT_FAILED,
} wifi_mgr_state_t;

typedef struct {
    char    ssid[33];
    int8_t  rssi;
    uint8_t authmode;
    bool    secure;
} wifi_mgr_ap_info_t;

/**
 * @brief Initialize Wi-Fi STA (reusing Matter's WIFI_STA_DEF if present),
 *        always starting WIFI_MODE_STA so on-device AP scan works even on first boot.
 *        If credentials are configured in NVS/Kconfig, initiates STA connection.
 * @return ESP_OK if STA started and connecting/connected;
 *         ESP_ERR_NOT_FOUND if STA started cleanly in idle mode without saved credentials.
 */
esp_err_t wifi_mgr_init(void);

/**
 * @brief Wait until Wi-Fi obtains an IPv4 address or timeout expires.
 */
esp_err_t wifi_mgr_wait_connected(uint32_t timeout_ms);

/**
 * @brief Check whether Wi-Fi STA is currently connected with a valid IPv4 address.
 */
bool wifi_mgr_is_connected(void);

/**
 * @brief Get current Wi-Fi manager state.
 */
wifi_mgr_state_t wifi_mgr_get_state(void);

/**
 * @brief Get the last IEEE 802.11 / ESP-IDF disconnect reason code (0 if none).
 */
uint8_t wifi_mgr_get_last_disconnect_reason(void);

/**
 * @brief Copy the current IPv4 address string (e.g. "192.168.1.42") into buf.
 *        Writes "0.0.0.0" if not connected.
 */
esp_err_t wifi_mgr_get_ip_str(char *buf, size_t buf_len);

/**
 * @brief Copy the currently connected/configured SSID into buf.
 */
esp_err_t wifi_mgr_get_ssid(char *buf, size_t buf_len);

/**
 * @brief Copy the STA MAC address string ("AA:BB:CC:DD:EE:FF") into buf.
 */
esp_err_t wifi_mgr_get_mac(char *buf, size_t buf_len);

/**
 * @brief Get current AP RSSI in dBm, or -127 if disconnected.
 */
int wifi_mgr_get_rssi(void);

/**
 * @brief Perform a blocking 2.4GHz Wi-Fi AP scan (call off the LVGL thread!).
 *        Does NOT disconnect if already connected; pauses reconnect/disconnects only
 *        when currently mid-connecting. Deduplicates SSIDs and sorts by RSSI descending.
 */
esp_err_t wifi_mgr_scan_sync(wifi_mgr_ap_info_t *out_aps, size_t max_aps, size_t *out_count);

/**
 * @brief Live-connect to the given SSID/password without rebooting (call off LVGL thread!).
 *        If persist_on_success is true, saves credentials to NVS once GOT_IP is received.
 *        On failure/timeout, restores prior working credentials if any were configured.
 */
esp_err_t wifi_mgr_connect_live(const char *ssid, const char *pass,
                                bool persist_on_success, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
