#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the optional on-demand SoftAP setup portal ("RoomRemote-Setup", 192.168.4.1)
 *        and HTTP configuration server on port 80.
 */
esp_err_t wifi_portal_start(void);

/**
 * @brief Stop the HTTP server and SoftAP, returning Wi-Fi to STA mode.
 */
void wifi_portal_stop(void);

/**
 * @brief Check whether the setup portal is currently running.
 */
bool wifi_portal_is_running(void);

/**
 * @brief Alias for wifi_portal_is_running().
 */
bool wifi_portal_is_active(void);

/**
 * @brief Get the SoftAP SSID string (e.g. "RoomRemote-Setup").
 */
const char *wifi_portal_get_ssid(void);

/**
 * @brief Get the SoftAP IPv4 string (e.g. "192.168.4.1").
 */
const char *wifi_portal_get_ip(void);

#ifdef __cplusplus
}
#endif
