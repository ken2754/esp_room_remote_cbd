#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CONFIG_SSID_MAX_LEN  33
#define APP_CONFIG_PASS_MAX_LEN  65
#define APP_CONFIG_ROOM_MAX_LEN  64
#define APP_CONFIG_FAV_MAX_LEN   96
#define APP_CONFIG_AC_IP_MAX_LEN 16

/**
 * @brief Initialize NVS flash and configuration storage.
 */
esp_err_t app_config_init(void);

/**
 * @brief Read Wi-Fi credentials from NVS, falling back to Kconfig defaults.
 */
esp_err_t app_config_get_wifi(char *ssid, size_t ssid_len, char *password, size_t pass_len);

/**
 * @brief Save Wi-Fi credentials to NVS.
 */
esp_err_t app_config_set_wifi(const char *ssid, const char *password);

/**
 * @brief Erase saved Wi-Fi credentials from NVS.
 */
esp_err_t app_config_clear_wifi(void);

/**
 * @brief Check whether a non-empty Wi-Fi SSID is configured (NVS or Kconfig).
 */
bool app_config_has_wifi_creds(void);

/**
 * @brief Read the last selected Sonos room name from NVS.
 * @return ESP_OK if found, ESP_ERR_NOT_FOUND if no room has been saved yet.
 */
esp_err_t app_config_get_last_room(char *room_name, size_t max_len);

/**
 * @brief Save the last selected Sonos room name to NVS.
 */
esp_err_t app_config_set_last_room(const char *room_name);

/**
 * @brief Read the default Sonos room name from NVS (aliases last_room).
 * @return ESP_OK if found, ESP_ERR_NOT_FOUND if unset.
 */
esp_err_t app_config_get_default_room(char *buf, size_t max_len);

/**
 * @brief Save the default Sonos room name to NVS (empty string clears it).
 */
esp_err_t app_config_set_default_room(const char *name);

/**
 * @brief Read the last selected Sonos Favorite name from NVS ("last_fav").
 * @return ESP_OK if found, ESP_ERR_NOT_FOUND if no favorite has been saved yet.
 */
esp_err_t app_config_get_last_favorite(char *fav_name, size_t max_len);

/**
 * @brief Save the last selected Sonos Favorite name to NVS (empty string clears it).
 */
esp_err_t app_config_set_last_favorite(const char *fav_name);

/**
 * @brief Get volume step per +/- tap (NVS override or Kconfig default, 1..10).
 */
int app_config_get_vol_step(void);

/**
 * @brief Save volume step to NVS (clamped to 1..10).
 */
esp_err_t app_config_set_vol_step(int step);

/**
 * @brief Get display auto-sleep/dim timeout in seconds (0 disables auto-sleep).
 */
int app_config_get_sleep_sec(void);

/**
 * @brief Save display auto-sleep/dim timeout in seconds to NVS (clamped to 0..600).
 */
esp_err_t app_config_set_sleep_sec(int sec);

/**
 * @brief Get persisted volume control mode (true = group volume, false = room volume).
 */
bool app_config_get_group_vol_mode(void);

/**
 * @brief Save volume control mode (true = group volume, false = room volume).
 */
esp_err_t app_config_set_group_vol_mode(bool group_vol);

/**
 * @brief Get persisted display rotation (0=0 deg Portrait, 1=90 deg, 2=180 deg, 3=270 deg). Default 0.
 */
int app_config_get_rotation(void);

/**
 * @brief Save display rotation to NVS (0..3).
 */
esp_err_t app_config_set_rotation(int rot);

/**
 * @brief Read ECHONET Lite AC IPv4 address from NVS ("app_cfg"/"ac_ip").
 * @return ESP_OK if found, ESP_ERR_NOT_FOUND if unset.
 */
esp_err_t app_config_get_ac_ip(char *buf, size_t max_len);

/**
 * @brief Save ECHONET Lite AC IPv4 address to NVS ("app_cfg"/"ac_ip").
 *        Empty string clears the key.
 */
esp_err_t app_config_set_ac_ip(const char *ip);

/**
 * @brief Get active TFT backlight brightness percentage (10..100). Default 85.
 */
int app_config_get_active_brightness(void);

/**
 * @brief Save active TFT backlight brightness percentage to NVS (clamped 10..100).
 */
esp_err_t app_config_set_active_brightness(int pct);

/**
 * @brief Get playback-dim TFT backlight brightness percentage (0..100). Default 20.
 */
int app_config_get_play_brightness(void);

/**
 * @brief Save playback-dim TFT backlight brightness percentage to NVS (clamped 0..100).
 */
esp_err_t app_config_set_play_brightness(int pct);

/**
 * @brief Get persisted playlist shuffle setting (true = shuffle ON, default true).
 */
bool app_config_get_shuffle(void);

/**
 * @brief Save playlist shuffle setting to NVS ("shuffle").
 */
esp_err_t app_config_set_shuffle(bool shuffle);

#ifdef __cplusplus
}
#endif
