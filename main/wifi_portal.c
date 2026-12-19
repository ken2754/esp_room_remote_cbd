#include "wifi_portal.h"
#include "app_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"

static const char *TAG = "wifi_portal";

#define PORTAL_AP_SSID  "RoomRemote-Setup"
#define PORTAL_AP_IP    "192.168.4.1"
#define MAX_POST_BODY   2048

static httpd_handle_t s_server = NULL;
static esp_netif_t *s_ap_netif = NULL;
static esp_timer_handle_t s_reboot_timer = NULL;
static bool s_portal_active = false;

static void reboot_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Rebooting to apply new settings...");
    esp_restart();
}

static void url_decode(char *dst, const char *src, size_t max_len)
{
    size_t written = 0;
    while (*src && written < max_len - 1) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            int hi = isdigit((unsigned char)src[1]) ? (src[1] - '0') : (toupper((unsigned char)src[1]) - 'A' + 10);
            int lo = isdigit((unsigned char)src[2]) ? (src[2] - '0') : (toupper((unsigned char)src[2]) - 'A' + 10);
            dst[written++] = (char)((hi << 4) | lo);
            src += 3;
        } else if (*src == '+') {
            dst[written++] = ' ';
            src++;
        } else {
            dst[written++] = *src++;
        }
    }
    dst[written] = '\0';
}

static void trim_inplace(char *str)
{
    char *start = str;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != str) {
        memmove(str, start, strlen(start) + 1);
    }
    size_t len = strlen(str);
    while (len > 0 && isspace((unsigned char)str[len - 1])) {
        str[--len] = '\0';
    }
}

static void html_escape(const char *src, char *dst, size_t dst_len)
{
    size_t out = 0;
    for (; *src && out < dst_len - 1; src++) {
        const char *rep = NULL;
        switch (*src) {
        case '&':  rep = "&amp;";  break;
        case '<':  rep = "&lt;";   break;
        case '>':  rep = "&gt;";   break;
        case '"':  rep = "&quot;"; break;
        case '\'': rep = "&#39;";  break;
        default: break;
        }
        if (rep) {
            size_t rlen = strlen(rep);
            if (out + rlen >= dst_len) {
                break;
            }
            memcpy(dst + out, rep, rlen);
            out += rlen;
        } else {
            dst[out++] = *src;
        }
    }
    dst[out] = '\0';
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    uint16_t ap_count = 0;
    wifi_ap_record_t *ap_records = NULL;

    if (esp_wifi_scan_start(NULL, true) == ESP_OK) {
        esp_wifi_scan_get_ap_num(&ap_count);
        if (ap_count > 16) {
            ap_count = 16;
        }
        if (ap_count > 0) {
            ap_records = malloc(sizeof(wifi_ap_record_t) * ap_count);
            if (ap_records) {
                esp_wifi_scan_get_ap_records(&ap_count, ap_records);
            } else {
                ap_count = 0;
            }
        }
    }

    char curr_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
    char curr_pass[APP_CONFIG_PASS_MAX_LEN] = {0};
    char curr_room[APP_CONFIG_ROOM_MAX_LEN] = {0};
    char curr_ac_ip[APP_CONFIG_AC_IP_MAX_LEN] = {0};
    app_config_get_wifi(curr_ssid, sizeof(curr_ssid), curr_pass, sizeof(curr_pass));
    app_config_get_default_room(curr_room, sizeof(curr_room));
    app_config_get_ac_ip(curr_ac_ip, sizeof(curr_ac_ip));
    int vol_step = app_config_get_vol_step();
    int sleep_sec = app_config_get_sleep_sec();
    bool group_vol = app_config_get_group_vol_mode();
    bool shuffle = app_config_get_shuffle();
    int rotation = app_config_get_rotation();
    int bri_act = app_config_get_active_brightness();
    int bri_ply = app_config_get_play_brightness();

    char esc_ssid[128];
    char esc_room[256];
    char esc_ac_ip[64];
    html_escape(curr_ssid, esc_ssid, sizeof(esc_ssid));
    html_escape(curr_room, esc_room, sizeof(esc_room));
    html_escape(curr_ac_ip, esc_ac_ip, sizeof(esc_ac_ip));

    httpd_resp_set_type(req, "text/html; charset=utf-8");

    httpd_resp_sendstr_chunk(req,
        "<!DOCTYPE html><html lang='ja'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Room Remote Setup</title>"
        "<style>"
        "body{font-family:sans-serif;margin:16px auto;max-width:480px;padding:0 12px;background:#f4f5f7;color:#222;}"
        "h2{margin:0 0 4px;font-size:20px;}"
        ".sub{color:#666;font-size:13px;margin:0 0 14px;}"
        ".card{background:#fff;border:1px solid #ddd;border-radius:8px;padding:12px 14px;margin-bottom:12px;}"
        "label{display:block;font-size:13px;font-weight:600;color:#444;margin-top:8px;}"
        "label:first-child{margin-top:0;}"
        "input[type=text],input[type=password],input[type=number],select{width:100%;box-sizing:border-box;padding:8px 10px;margin-top:4px;border:1px solid #ccc;border-radius:5px;font-size:15px;background:#fff;}"
        ".chk{display:flex;align-items:center;gap:8px;margin-top:10px;font-size:14px;font-weight:600;color:#333;}"
        ".chk input{width:18px;height:18px;}"
        ".aps{display:flex;flex-wrap:wrap;gap:6px;margin-top:6px;}"
        ".ap{background:#eef3fb;border:1px solid #c5d6f3;border-radius:14px;padding:4px 10px;font-size:12px;color:#1a4b9c;cursor:pointer;}"
        ".hint{font-size:12px;color:#777;margin:4px 0 0;}"
        "button.save{width:100%;padding:12px;background:#1a73e8;color:#fff;border:none;border-radius:6px;font-size:16px;font-weight:bold;cursor:pointer;margin-top:6px;}"
        "</style></head><body>"
        "<h2>Room Remote (ES3C40P) 設定 / Setup</h2>"
        "<p class='sub'>Wi-Fi・Sonos・表示・エアコン連動設定を保存します。</p>");

    if (ap_records && ap_count > 0) {
        httpd_resp_sendstr_chunk(req,
            "<div class='card'><label>検出されたWi-Fi / Nearby APs (タップで入力)</label><div class='aps'>");
        for (uint16_t i = 0; i < ap_count; i++) {
            const char *ap_ssid = (const char *)ap_records[i].ssid;
            if (ap_ssid[0] == '\0') {
                continue;
            }
            char esc_ap[128];
            html_escape(ap_ssid, esc_ap, sizeof(esc_ap));
            char chip[512];
            snprintf(chip, sizeof(chip),
                     "<button type='button' class='ap' onclick=\"document.getElementById('ssid').value=this.dataset.s\" data-s='%s'>%s (%d)</button>",
                     esc_ap, esc_ap, ap_records[i].rssi);
            httpd_resp_sendstr_chunk(req, chip);
        }
        httpd_resp_sendstr_chunk(req, "</div></div>");
    }

    if (ap_records) {
        free(ap_records);
        ap_records = NULL;
    }

    char chunk[2048];
    snprintf(chunk, sizeof(chunk),
        "<form method='POST' action='/save'>"
        "<div class='card'>"
        "<label>Wi-Fi SSID</label>"
        "<input id='ssid' type='text' name='ssid' value='%s' maxlength='32' required placeholder='2.4GHz SSID'>"
        "<label>Wi-Fi Password</label>"
        "<input type='password' name='password' value='' maxlength='64' placeholder='変更しない場合は空欄 / Leave blank to keep'>"
        "</div>",
        esc_ssid);
    httpd_resp_sendstr_chunk(req, chunk);

    snprintf(chunk, sizeof(chunk),
        "<div class='card'>"
        "<label>Default Room Name / 起動時の部屋名</label>"
        "<input type='text' name='default_room' value='%s' maxlength='63' placeholder='例: Living Room (空欄で自動)'>"
        "<label>Volume Step / 音量ステップ (1-10)</label>"
        "<input type='number' name='vol_step' min='1' max='10' value='%d'>"
        "<label>Display Sleep Timeout (sec) / 自動ディム・消灯秒数 (0=無効)</label>"
        "<input type='number' name='sleep_sec' min='0' max='600' value='%d'>"
        "<label>Display Rotation / 画面回転</label>"
        "<select name='rot'>"
        "<option value='0'%s>0&deg; (Portrait 320x480)</option>"
        "<option value='1'%s>90&deg; (Landscape 480x320)</option>"
        "<option value='2'%s>180&deg; (Portrait Inverted)</option>"
        "<option value='3'%s>270&deg; (Landscape Inverted)</option>"
        "</select>"
        "<label class='chk'><input type='checkbox' name='group_vol' value='1'%s> Group Volume Mode / グループ音量</label>"
        "<label class='chk'><input type='checkbox' name='shuffle' value='1'%s> Playlist Shuffle / プレイリストシャッフル</label>"
        "</div>",
        esc_room, vol_step, sleep_sec,
        rotation == 0 ? " selected" : "",
        rotation == 1 ? " selected" : "",
        rotation == 2 ? " selected" : "",
        rotation == 3 ? " selected" : "",
        group_vol ? " checked" : "",
        shuffle ? " checked" : "");
    httpd_resp_sendstr_chunk(req, chunk);

    snprintf(chunk, sizeof(chunk),
        "<div class='card'>"
        "<label>Active Backlight Brightness (%) / 通常時の画面輝度 (10-100)</label>"
        "<input type='number' name='bri_act' min='10' max='100' value='%d'>"
        "<label>Playback Dim Brightness (%) / 再生中ディム時の輝度 (0-100)</label>"
        "<input type='number' name='bri_ply' min='0' max='100' value='%d'>"
        "</div>"
        "<div class='card'>"
        "<label>AC IP Address (ECHONET Lite) / エアコン IP アドレス</label>"
        "<input type='text' name='ac_ip' value='%s' maxlength='15' placeholder='例: 192.168.0.160'>"
        "<p class='hint'>エアコン電源連動（Node 2 サーキュレーター専用）の監視先 IPv4 アドレス。</p>"
        "</div>"
        "<button class='save' type='submit'>保存して再起動 / Save &amp; Reboot</button>"
        "</form></body></html>",
        bri_act, bri_ply, esc_ac_ip);
    httpd_resp_sendstr_chunk(req, chunk);
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t save_post_handler(httpd_req_t *req)
{
    int content_len = req->content_len;
    if (content_len <= 0 || content_len > MAX_POST_BODY) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request body");
        return ESP_FAIL;
    }

    char *buf = calloc(1, (size_t)content_len + 1);
    if (!buf) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    int received = 0;
    while (received < content_len) {
        int r = httpd_req_recv(req, buf + received, content_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(buf);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        received += r;
    }
    buf[received] = '\0';

    char new_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
    char new_pass[APP_CONFIG_PASS_MAX_LEN] = {0};
    char new_room[APP_CONFIG_ROOM_MAX_LEN] = {0};
    char new_ac_ip[APP_CONFIG_AC_IP_MAX_LEN] = {0};
    int new_vol_step = app_config_get_vol_step();
    int new_sleep_sec = app_config_get_sleep_sec();
    int new_rot = app_config_get_rotation();
    int new_bri_act = app_config_get_active_brightness();
    int new_bri_ply = app_config_get_play_brightness();
    bool new_group_vol = false;
    bool new_shuffle = false;
    bool has_ssid = false;
    bool has_room = false;
    bool has_ac_ip = false;

    char *saveptr = NULL;
    char *pair = strtok_r(buf, "&", &saveptr);
    while (pair) {
        char *eq = strchr(pair, '=');
        if (eq) {
            *eq = '\0';
            const char *key = pair;
            const char *val = eq + 1;

            if (strcmp(key, "ssid") == 0) {
                url_decode(new_ssid, val, sizeof(new_ssid));
                trim_inplace(new_ssid);
                has_ssid = true;
            } else if (strcmp(key, "password") == 0) {
                url_decode(new_pass, val, sizeof(new_pass));
            } else if (strcmp(key, "default_room") == 0) {
                url_decode(new_room, val, sizeof(new_room));
                trim_inplace(new_room);
                has_room = true;
            } else if (strcmp(key, "ac_ip") == 0) {
                url_decode(new_ac_ip, val, sizeof(new_ac_ip));
                trim_inplace(new_ac_ip);
                has_ac_ip = true;
            } else if (strcmp(key, "vol_step") == 0) {
                char tmp[16];
                url_decode(tmp, val, sizeof(tmp));
                new_vol_step = atoi(tmp);
            } else if (strcmp(key, "sleep_sec") == 0) {
                char tmp[16];
                url_decode(tmp, val, sizeof(tmp));
                new_sleep_sec = atoi(tmp);
            } else if (strcmp(key, "rot") == 0) {
                char tmp[16];
                url_decode(tmp, val, sizeof(tmp));
                new_rot = atoi(tmp);
            } else if (strcmp(key, "bri_act") == 0) {
                char tmp[16];
                url_decode(tmp, val, sizeof(tmp));
                new_bri_act = atoi(tmp);
            } else if (strcmp(key, "bri_ply") == 0) {
                char tmp[16];
                url_decode(tmp, val, sizeof(tmp));
                new_bri_ply = atoi(tmp);
            } else if (strcmp(key, "group_vol") == 0) {
                new_group_vol = true;
            } else if (strcmp(key, "shuffle") == 0) {
                new_shuffle = true;
            }
        }
        pair = strtok_r(NULL, "&", &saveptr);
    }

    free(buf);

    if (has_ssid && new_ssid[0] != '\0') {
        if (new_pass[0] == '\0') {
            char cur_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
            char cur_pass[APP_CONFIG_PASS_MAX_LEN] = {0};
            app_config_get_wifi(cur_ssid, sizeof(cur_ssid), cur_pass, sizeof(cur_pass));
            if (strcmp(cur_ssid, new_ssid) == 0) {
                strlcpy(new_pass, cur_pass, sizeof(new_pass));
            }
        }
        app_config_set_wifi(new_ssid, new_pass);
    }

    if (has_room) {
        app_config_set_default_room(new_room);
    }
    if (has_ac_ip) {
        app_config_set_ac_ip(new_ac_ip);
    }
    app_config_set_vol_step(new_vol_step);
    app_config_set_sleep_sec(new_sleep_sec);
    app_config_set_rotation(new_rot);
    app_config_set_active_brightness(new_bri_act);
    app_config_set_play_brightness(new_bri_ply);
    app_config_set_group_vol_mode(new_group_vol);
    app_config_set_shuffle(new_shuffle);

    ESP_LOGI(TAG, "Settings saved via portal (vol_step=%d, sleep_sec=%d, rot=%d, bri=%d%%/%d%%). Rebooting in 1.5s...",
             app_config_get_vol_step(), app_config_get_sleep_sec(), app_config_get_rotation(),
             app_config_get_active_brightness(), app_config_get_play_brightness());

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req,
        "<!DOCTYPE html><html lang='ja'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Saved</title>"
        "<style>body{font-family:sans-serif;margin:40px auto;max-width:420px;padding:0 16px;text-align:center;color:#222;}</style>"
        "</head><body>"
        "<h2>設定を保存しました / Settings Saved</h2>"
        "<p>まもなく再起動します。通常のWi-Fiネットワークへ戻してください。</p>"
        "<p style='color:#666;font-size:13px;'>Rebooting device...</p>"
        "</body></html>",
        HTTPD_RESP_USE_STRLEN);

    if (!s_reboot_timer) {
        const esp_timer_create_args_t args = {
            .callback = reboot_timer_cb,
            .name = "portal_reboot",
        };
        esp_timer_create(&args, &s_reboot_timer);
    }
    if (s_reboot_timer) {
        esp_timer_stop(s_reboot_timer);
        esp_timer_start_once(s_reboot_timer, 1500ULL * 1000ULL);
    } else {
        esp_restart();
    }

    return ESP_OK;
}

esp_err_t wifi_portal_start(void)
{
    if (s_portal_active) {
        return ESP_OK;
    }

    if (!s_ap_netif) {
        s_ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (!s_ap_netif) {
            s_ap_netif = esp_netif_create_default_wifi_ap();
        }
        if (!s_ap_netif) {
            ESP_LOGE(TAG, "Failed to create default Wi-Fi AP netif");
            return ESP_FAIL;
        }
    }

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid = PORTAL_AP_SSID,
            .ssid_len = sizeof(PORTAL_AP_SSID) - 1,
            .channel = 1,
            .password = "",
            .max_connection = 4,
            .authmode = WIFI_AUTH_OPEN,
        },
    };

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode(APSTA) failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config(AP) failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        return err;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 4;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    cfg.lru_purge_enable = true;

    err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        esp_wifi_set_mode(WIFI_MODE_STA);
        return err;
    }

    static const httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t save_uri = {
        .uri = "/save",
        .method = HTTP_POST,
        .handler = save_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(s_server, &root_uri);
    httpd_register_uri_handler(s_server, &save_uri);

    s_portal_active = true;
    ESP_LOGI(TAG, "Setup portal started: SSID='%s', URL=http://%s/", PORTAL_AP_SSID, PORTAL_AP_IP);
    return ESP_OK;
}

void wifi_portal_stop(void)
{
    if (!s_portal_active) {
        return;
    }

    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }

    esp_wifi_set_mode(WIFI_MODE_STA);
    if (app_config_has_wifi_creds()) {
        esp_wifi_connect();
    }

    s_portal_active = false;
    ESP_LOGI(TAG, "Setup portal stopped");
}

bool wifi_portal_is_running(void)
{
    return s_portal_active;
}

bool wifi_portal_is_active(void)
{
    return s_portal_active;
}

const char *wifi_portal_get_ssid(void)
{
    return PORTAL_AP_SSID;
}

const char *wifi_portal_get_ip(void)
{
    return PORTAL_AP_IP;
}
