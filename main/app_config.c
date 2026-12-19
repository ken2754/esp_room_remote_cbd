#include "app_config.h"

#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "app_config";

#define NVS_NAMESPACE     "sonos_cfg"
#define NVS_NS_MATTER_APP "app_cfg"
#define KEY_WIFI_SSID     "wifi_ssid"
#define KEY_WIFI_PASS     "wifi_pass"
#define KEY_LAST_ROOM     "last_room"
#define KEY_LAST_FAV      "last_fav"
#define KEY_VOL_STEP      "vol_step"
#define KEY_SLEEP_SEC     "sleep_sec"
#define KEY_GRP_VOL       "grp_vol"
#define KEY_ROTATION      "rot"
#define KEY_BRI_ACTIVE    "bri_act"
#define KEY_BRI_PLAY      "bri_ply"
#define KEY_SHUFFLE       "shuffle"
#define KEY_AC_IP         "ac_ip"

#ifndef CONFIG_SONOS_REMOTE_WIFI_SSID
#define CONFIG_SONOS_REMOTE_WIFI_SSID ""
#endif

#ifndef CONFIG_SONOS_REMOTE_WIFI_PASSWORD
#define CONFIG_SONOS_REMOTE_WIFI_PASSWORD ""
#endif

#ifndef CONFIG_SONOS_REMOTE_VOL_STEP
#define CONFIG_SONOS_REMOTE_VOL_STEP 2
#endif

#ifndef CONFIG_SONOS_REMOTE_SLEEP_SEC
#define CONFIG_SONOS_REMOTE_SLEEP_SEC 45
#endif

#ifndef CONFIG_ROOM_REMOTE_ACTIVE_BRIGHTNESS
#define CONFIG_ROOM_REMOTE_ACTIVE_BRIGHTNESS 85
#endif

#ifndef CONFIG_ROOM_REMOTE_PLAY_BRIGHTNESS
#define CONFIG_ROOM_REMOTE_PLAY_BRIGHTNESS 20
#endif

static bool s_initialized = false;

esp_err_t app_config_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition truncated or version changed, erasing...");
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_flash_erase failed: %s", esp_err_to_name(err));
            return err;
        }
        err = nvs_flash_init();
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "Config initialized (vol_step=%d, sleep_sec=%d, rot=%d, bri=%d%%/%d%%)",
             app_config_get_vol_step(), app_config_get_sleep_sec(),
             app_config_get_rotation(),
             app_config_get_active_brightness(), app_config_get_play_brightness());
    return ESP_OK;
}

esp_err_t app_config_get_wifi(char *ssid, size_t ssid_len, char *password, size_t pass_len)
{
    if (!ssid || ssid_len == 0 || !password || pass_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ssid[0] = '\0';
    password[0] = '\0';

    nvs_handle_t handle;
    bool loaded_from_nvs = false;

    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        size_t req_ssid = ssid_len;
        if (nvs_get_str(handle, KEY_WIFI_SSID, ssid, &req_ssid) == ESP_OK && ssid[0] != '\0') {
            loaded_from_nvs = true;
            size_t req_pass = pass_len;
            if (nvs_get_str(handle, KEY_WIFI_PASS, password, &req_pass) != ESP_OK) {
                password[0] = '\0';
            }
        }
        nvs_close(handle);
    }

    if (!loaded_from_nvs) {
        strlcpy(ssid, CONFIG_SONOS_REMOTE_WIFI_SSID, ssid_len);
        strlcpy(password, CONFIG_SONOS_REMOTE_WIFI_PASSWORD, pass_len);
    }

    return ESP_OK;
}

esp_err_t app_config_set_wifi(const char *ssid, const char *password)
{
    if (!ssid) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(handle, KEY_WIFI_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, KEY_WIFI_PASS, password ? password : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }

    nvs_close(handle);
    return err;
}

esp_err_t app_config_clear_wifi(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    esp_err_t e1 = nvs_erase_key(handle, KEY_WIFI_SSID);
    esp_err_t e2 = nvs_erase_key(handle, KEY_WIFI_PASS);
    if (e1 == ESP_ERR_NVS_NOT_FOUND) e1 = ESP_OK;
    if (e2 == ESP_ERR_NVS_NOT_FOUND) e2 = ESP_OK;

    err = (e1 != ESP_OK) ? e1 : e2;
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

bool app_config_has_wifi_creds(void)
{
    char ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
    char pass[APP_CONFIG_PASS_MAX_LEN] = {0};
    if (app_config_get_wifi(ssid, sizeof(ssid), pass, sizeof(pass)) != ESP_OK) {
        return false;
    }
    return ssid[0] != '\0';
}

esp_err_t app_config_get_last_room(char *room_name, size_t max_len)
{
    if (!room_name || max_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    room_name[0] = '\0';

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    size_t req = max_len;
    err = nvs_get_str(handle, KEY_LAST_ROOM, room_name, &req);
    nvs_close(handle);

    if (err != ESP_OK || room_name[0] == '\0') {
        room_name[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t app_config_set_last_room(const char *room_name)
{
    if (!room_name) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    if (room_name[0] != '\0') {
        err = nvs_set_str(handle, KEY_LAST_ROOM, room_name);
    } else {
        err = nvs_erase_key(handle, KEY_LAST_ROOM);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }

    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }

    nvs_close(handle);
    return err;
}

esp_err_t app_config_get_default_room(char *buf, size_t max_len)
{
    return app_config_get_last_room(buf, max_len);
}

esp_err_t app_config_set_default_room(const char *name)
{
    return app_config_set_last_room(name ? name : "");
}

esp_err_t app_config_get_last_favorite(char *fav_name, size_t max_len)
{
    if (!fav_name || max_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    fav_name[0] = '\0';

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    size_t req = max_len;
    err = nvs_get_str(handle, KEY_LAST_FAV, fav_name, &req);
    nvs_close(handle);

    if (err != ESP_OK || fav_name[0] == '\0') {
        fav_name[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t app_config_set_last_favorite(const char *fav_name)
{
    if (!fav_name) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    if (fav_name[0] != '\0') {
        err = nvs_set_str(handle, KEY_LAST_FAV, fav_name);
    } else {
        err = nvs_erase_key(handle, KEY_LAST_FAV);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }

    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }

    nvs_close(handle);
    return err;
}

int app_config_get_vol_step(void)
{
    int32_t val = CONFIG_SONOS_REMOTE_VOL_STEP;
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_i32(handle, KEY_VOL_STEP, &val) != ESP_OK || val < 1 || val > 10) {
            val = CONFIG_SONOS_REMOTE_VOL_STEP;
        }
        nvs_close(handle);
    }
    return (int)val;
}

esp_err_t app_config_set_vol_step(int step)
{
    if (step < 1) {
        step = 1;
    } else if (step > 10) {
        step = 10;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_i32(handle, KEY_VOL_STEP, (int32_t)step);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

int app_config_get_sleep_sec(void)
{
    int32_t val = CONFIG_SONOS_REMOTE_SLEEP_SEC;
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_i32(handle, KEY_SLEEP_SEC, &val) != ESP_OK || val < 0 || val > 600) {
            val = CONFIG_SONOS_REMOTE_SLEEP_SEC;
        }
        nvs_close(handle);
    }
    return (int)val;
}

esp_err_t app_config_set_sleep_sec(int sec)
{
    if (sec < 0) {
        sec = 0;
    } else if (sec > 600) {
        sec = 600;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_i32(handle, KEY_SLEEP_SEC, (int32_t)sec);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

bool app_config_get_group_vol_mode(void)
{
    uint8_t val = 1; /* default to group volume */
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_u8(handle, KEY_GRP_VOL, &val) != ESP_OK) {
            val = 1;
        }
        nvs_close(handle);
    }
    return val != 0;
}

esp_err_t app_config_set_group_vol_mode(bool group_vol)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(handle, KEY_GRP_VOL, group_vol ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

int app_config_get_rotation(void)
{
    uint8_t val = 0; /* default 0 = portrait 320x480 */
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_u8(handle, KEY_ROTATION, &val) != ESP_OK || val > 3) {
            val = 0;
        }
        nvs_close(handle);
    }
    return (int)val;
}

esp_err_t app_config_set_rotation(int rot)
{
    uint8_t val = (uint8_t)(rot & 3);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(handle, KEY_ROTATION, val);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

esp_err_t app_config_get_ac_ip(char *buf, size_t max_len)
{
    if (!buf || max_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    buf[0] = '\0';

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NS_MATTER_APP, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    size_t req = max_len;
    err = nvs_get_str(handle, KEY_AC_IP, buf, &req);
    nvs_close(handle);

    if (err != ESP_OK || buf[0] == '\0') {
        buf[0] = '\0';
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t app_config_set_ac_ip(const char *ip)
{
    if (!ip) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NS_MATTER_APP, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    if (ip[0] != '\0') {
        err = nvs_set_str(handle, KEY_AC_IP, ip);
    } else {
        err = nvs_erase_key(handle, KEY_AC_IP);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }

    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

int app_config_get_active_brightness(void)
{
    uint8_t val = CONFIG_ROOM_REMOTE_ACTIVE_BRIGHTNESS;
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_u8(handle, KEY_BRI_ACTIVE, &val) != ESP_OK || val < 10 || val > 100) {
            val = CONFIG_ROOM_REMOTE_ACTIVE_BRIGHTNESS;
        }
        nvs_close(handle);
    }
    return (int)val;
}

esp_err_t app_config_set_active_brightness(int pct)
{
    if (pct < 10) {
        pct = 10;
    } else if (pct > 100) {
        pct = 100;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(handle, KEY_BRI_ACTIVE, (uint8_t)pct);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

int app_config_get_play_brightness(void)
{
    uint8_t val = CONFIG_ROOM_REMOTE_PLAY_BRIGHTNESS;
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_u8(handle, KEY_BRI_PLAY, &val) != ESP_OK || val > 100) {
            val = CONFIG_ROOM_REMOTE_PLAY_BRIGHTNESS;
        }
        nvs_close(handle);
    }
    return (int)val;
}

esp_err_t app_config_set_play_brightness(int pct)
{
    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(handle, KEY_BRI_PLAY, (uint8_t)pct);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

bool app_config_get_shuffle(void)
{
    uint8_t val = 1; /* default ON */
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_u8(handle, KEY_SHUFFLE, &val) != ESP_OK) {
            val = 1;
        }
        nvs_close(handle);
    }
    return val != 0;
}

esp_err_t app_config_set_shuffle(bool shuffle)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_u8(handle, KEY_SHUFFLE, shuffle ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}
