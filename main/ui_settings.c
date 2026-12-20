#include "ui_internal.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_controller.h"
#include "artwork_mgr.h"
#include "display_drv.h"
#include "lv_jp_font.h"
#include "matter_controller.h"
#include "wifi_mgr.h"
#include "wifi_portal.h"

static const char *TAG = "ui_settings";

#define MAX_SCAN_APS            20
#define WIFI_CONNECT_TIMEOUT_MS 15000

typedef enum {
    SET_PAGE_WIFI = 0,
    SET_PAGE_SONOS,
    SET_PAGE_DISPLAY,
    SET_PAGE_PLUGS,
    SET_PAGE_INFO,
    SET_PAGE_COUNT,
} settings_subpage_t;

typedef enum {
    WIFI_BG_IDLE = 0,
    WIFI_BG_SCANNING,
    WIFI_BG_CONNECTING,
} wifi_bg_state_t;

/* Shared background Wi-Fi operation state (NEVER touches LVGL from bg task!) */
static portMUX_TYPE s_bg_lock = portMUX_INITIALIZER_UNLOCKED;
static wifi_bg_state_t s_bg_state = WIFI_BG_IDLE;
static bool s_scan_done_flag = false;
static esp_err_t s_scan_err = ESP_OK;
static wifi_mgr_ap_info_t s_scan_aps[MAX_SCAN_APS];
static size_t s_scan_count = 0;

static bool s_conn_done_flag = false;
static esp_err_t s_conn_err = ESP_OK;
static char s_conn_target_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
static char s_conn_target_pass[APP_CONFIG_PASS_MAX_LEN] = {0};

/* Persisted across rotations */
static settings_subpage_t s_cur_page = SET_PAGE_WIFI;
static bool s_first_boot_scan_pending = false;

/* Widget handles */
static lv_obj_t *s_sub_btns[SET_PAGE_COUNT] = { NULL };
static lv_obj_t *s_sub_lbls[SET_PAGE_COUNT] = { NULL };
static lv_obj_t *s_sub_pages[SET_PAGE_COUNT] = { NULL };

/* Wi-Fi widgets */
static lv_obj_t *s_wifi_status_lbl = NULL;
static lv_obj_t *s_wifi_scan_btn = NULL;
static lv_obj_t *s_wifi_scan_spin = NULL;
static lv_obj_t *s_wifi_ap_list = NULL;
static lv_obj_t *s_portal_sw = NULL;
static lv_obj_t *s_portal_info_lbl = NULL;

/* Wi-Fi Password Modal */
static lv_obj_t *s_pw_modal = NULL;
static lv_obj_t *s_pw_ta = NULL;
static lv_obj_t *s_pw_kb = NULL;
static lv_obj_t *s_pw_eye_lbl = NULL;
static lv_obj_t *s_pw_msg_lbl = NULL;
static lv_obj_t *s_pw_spin = NULL;
static lv_obj_t *s_pw_conn_btn = NULL;
static char s_pw_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
static bool s_pw_hidden = true;

/* Sonos widgets */
static lv_obj_t *s_sonos_room_lbl = NULL;
static lv_obj_t *s_sonos_grp_sw = NULL;
static lv_obj_t *s_sonos_shuf_sw = NULL;
static lv_obj_t *s_sonos_step_lbl = NULL;

/* Display widgets */
static lv_obj_t *s_rot_btns[4] = { NULL };
static lv_obj_t *s_act_bri_slider = NULL;
static lv_obj_t *s_act_bri_lbl = NULL;
static lv_obj_t *s_dim_bri_slider = NULL;
static lv_obj_t *s_dim_bri_lbl = NULL;
static lv_obj_t *s_sleep_btns[7] = { NULL };

static const int k_sleep_opts[7] = { 0, 15, 30, 45, 60, 120, 300 };
static const char *const k_sleep_names[7] = { "Off", "15s", "30s", "45s", "60s", "2m", "5m" };

/* Smart Plugs & ECHONET Lite widgets */
static lv_obj_t *s_plug1_info_lbl = NULL;
static lv_obj_t *s_plug2_info_lbl = NULL;
static lv_obj_t *s_ac_ip_lbl = NULL;
static lv_obj_t *s_ac_stat_lbl = NULL;

/* AC IPv4 Numeric Keypad Modal */
static lv_obj_t *s_ip_modal = NULL;
static lv_obj_t *s_ip_disp_lbl = NULL;
static lv_obj_t *s_ip_err_lbl = NULL;
static char s_ip_buf[APP_CONFIG_AC_IP_MAX_LEN] = {0};

/* System Info widgets (2-column in landscape, 1-column in portrait) */
static lv_obj_t *s_info_left_lbl = NULL;
static lv_obj_t *s_info_right_lbl = NULL;

/* =========================================================================
 * Background FreeRTOS Tasks (Wi-Fi Scan & Live Connect)
 * ========================================================================= */
static void wifi_scan_bg_task(void *arg)
{
    (void)arg;
    wifi_mgr_ap_info_t local_aps[MAX_SCAN_APS];
    size_t count = 0;

    esp_err_t err = wifi_mgr_scan_sync(local_aps, MAX_SCAN_APS, &count);

    portENTER_CRITICAL(&s_bg_lock);
    s_scan_err = err;
    s_scan_count = (err == ESP_OK) ? count : 0;
    if (s_scan_count > 0) {
        memcpy(s_scan_aps, local_aps, s_scan_count * sizeof(wifi_mgr_ap_info_t));
    }
    s_bg_state = WIFI_BG_IDLE;
    s_scan_done_flag = true;
    portEXIT_CRITICAL(&s_bg_lock);

    vTaskDelete(NULL);
}

static void wifi_connect_bg_task(void *arg)
{
    (void)arg;
    char ssid[APP_CONFIG_SSID_MAX_LEN];
    char pass[APP_CONFIG_PASS_MAX_LEN];

    portENTER_CRITICAL(&s_bg_lock);
    snprintf(ssid, sizeof(ssid), "%s", s_conn_target_ssid);
    snprintf(pass, sizeof(pass), "%s", s_conn_target_pass);
    portEXIT_CRITICAL(&s_bg_lock);

    esp_err_t err = wifi_mgr_connect_live(ssid, pass, true, WIFI_CONNECT_TIMEOUT_MS);

    portENTER_CRITICAL(&s_bg_lock);
    s_conn_err = err;
    s_bg_state = WIFI_BG_IDLE;
    s_conn_done_flag = true;
    portEXIT_CRITICAL(&s_bg_lock);

    vTaskDelete(NULL);
}

static void start_wifi_scan(void)
{
    bool busy = false;
    portENTER_CRITICAL(&s_bg_lock);
    if (s_bg_state != WIFI_BG_IDLE) {
        busy = true;
    } else {
        s_bg_state = WIFI_BG_SCANNING;
        s_scan_done_flag = false;
    }
    portEXIT_CRITICAL(&s_bg_lock);

    if (busy) {
        return;
    }

    if (s_wifi_scan_spin) {
        lv_obj_remove_flag(s_wifi_scan_spin, LV_OBJ_FLAG_HIDDEN);
    }

    ESP_LOGI(TAG, "Starting background Wi-Fi AP scan");
    BaseType_t rc = xTaskCreate(wifi_scan_bg_task, "wifi_scan", 4096, NULL, 3, NULL);
    if (rc != pdPASS) {
        portENTER_CRITICAL(&s_bg_lock);
        s_bg_state = WIFI_BG_IDLE;
        portEXIT_CRITICAL(&s_bg_lock);
        if (s_wifi_scan_spin) {
            lv_obj_add_flag(s_wifi_scan_spin, LV_OBJ_FLAG_HIDDEN);
        }
        ui_manager_show_toast_lvgl("Scan task failed");
    }
}

static void start_wifi_connect(const char *ssid, const char *pass)
{
    bool busy = false;
    portENTER_CRITICAL(&s_bg_lock);
    if (s_bg_state != WIFI_BG_IDLE) {
        busy = true;
    } else {
        s_bg_state = WIFI_BG_CONNECTING;
        s_conn_done_flag = false;
        snprintf(s_conn_target_ssid, sizeof(s_conn_target_ssid), "%s", ssid ? ssid : "");
        snprintf(s_conn_target_pass, sizeof(s_conn_target_pass), "%s", pass ? pass : "");
    }
    portEXIT_CRITICAL(&s_bg_lock);

    if (busy) {
        ui_manager_show_toast_lvgl("Wi-Fi busy...");
        return;
    }

    if (s_pw_spin) lv_obj_remove_flag(s_pw_spin, LV_OBJ_FLAG_HIDDEN);
    if (s_pw_msg_lbl) {
        lv_label_set_text(s_pw_msg_lbl, "Connecting...");
        lv_obj_set_style_text_color(s_pw_msg_lbl, UI_COL_ACCENT, 0);
    }
    if (s_pw_conn_btn) lv_obj_add_state(s_pw_conn_btn, LV_STATE_DISABLED);
    if (s_pw_kb) lv_obj_add_flag(s_pw_kb, LV_OBJ_FLAG_HIDDEN);

    ESP_LOGI(TAG, "Starting background Wi-Fi connect to '%s'", ssid ? ssid : "");
    BaseType_t rc = xTaskCreate(wifi_connect_bg_task, "wifi_conn", 4096, NULL, 3, NULL);
    if (rc != pdPASS) {
        portENTER_CRITICAL(&s_bg_lock);
        s_bg_state = WIFI_BG_IDLE;
        portEXIT_CRITICAL(&s_bg_lock);
        ui_manager_show_toast_lvgl("Connect task failed");
    }
}

/* =========================================================================
 * Wi-Fi Password Modal (LVGL Textarea + Eye Toggle + Keyboard)
 * ========================================================================= */
static void close_pw_modal(void)
{
    if (s_pw_modal) {
        lv_obj_delete(s_pw_modal);
        s_pw_modal = NULL;
        s_pw_ta = NULL;
        s_pw_kb = NULL;
        s_pw_eye_lbl = NULL;
        s_pw_msg_lbl = NULL;
        s_pw_spin = NULL;
        s_pw_conn_btn = NULL;
    }
}

static void on_pw_cancel(lv_event_t *e)
{
    (void)e;
    close_pw_modal();
}

static void on_pw_eye_toggle(lv_event_t *e)
{
    (void)e;
    s_pw_hidden = !s_pw_hidden;
    if (s_pw_ta) {
        lv_textarea_set_password_mode(s_pw_ta, s_pw_hidden);
    }
    if (s_pw_eye_lbl) {
        lv_label_set_text(s_pw_eye_lbl, s_pw_hidden ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_EYE_OPEN);
    }
}

static void on_pw_submit(lv_event_t *e)
{
    (void)e;
    if (!s_pw_ta) {
        return;
    }
    const char *pass = lv_textarea_get_text(s_pw_ta);
    start_wifi_connect(s_pw_ssid, pass ? pass : "");
}

static void on_pw_kb_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        on_pw_submit(e);
    } else if (code == LV_EVENT_CANCEL) {
        close_pw_modal();
    }
}

static void open_pw_modal(const char *ssid)
{
    close_pw_modal();

    snprintf(s_pw_ssid, sizeof(s_pw_ssid), "%s", ssid ? ssid : "");
    s_pw_hidden = true;

    int w = 320, h = 480;
    display_drv_get_res(&w, &h);
    bool landscape = (w > h);

    s_pw_modal = lv_obj_create(lv_screen_active());
    ui_style_clean_container(s_pw_modal);
    lv_obj_set_size(s_pw_modal, w, h);
    lv_obj_set_pos(s_pw_modal, 0, 0);
    lv_obj_set_style_bg_color(s_pw_modal, UI_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_pw_modal, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(s_pw_modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(s_pw_modal, 8, 0);
    lv_obj_set_style_pad_row(s_pw_modal, 6, 0);
    lv_obj_remove_flag(s_pw_modal, LV_OBJ_FLAG_SCROLLABLE);

    /* Top Header */
    lv_obj_t *hdr = lv_obj_create(s_pw_modal);
    ui_style_clean_container(hdr);
    lv_obj_set_width(hdr, LV_PCT(100));
    lv_obj_set_height(hdr, 36);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text_fmt(title, LV_SYMBOL_WIFI " %s", s_pw_ssid);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(title, 1);
    lv_obj_set_style_text_font(title, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(title, UI_COL_TEXT, 0);

    lv_obj_t *btn_cancel = lv_button_create(hdr);
    lv_obj_set_size(btn_cancel, 72, 32);
    lv_obj_set_style_radius(btn_cancel, 8, 0);
    lv_obj_set_style_bg_color(btn_cancel, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(btn_cancel, 0, 0);
    lv_obj_add_event_cb(btn_cancel, on_pw_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(btn_cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_14, 0);
    lv_obj_center(cl);

    /* Password Input Row */
    lv_obj_t *in_row = lv_obj_create(s_pw_modal);
    ui_style_clean_container(in_row);
    lv_obj_set_width(in_row, LV_PCT(100));
    lv_obj_set_height(in_row, 44);
    lv_obj_set_flex_flow(in_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(in_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(in_row, 6, 0);

    s_pw_ta = lv_textarea_create(in_row);
    lv_textarea_set_one_line(s_pw_ta, true);
    lv_textarea_set_password_mode(s_pw_ta, true);
    lv_textarea_set_max_length(s_pw_ta, 64);
    lv_textarea_set_placeholder_text(s_pw_ta, "WPA Password");
    lv_obj_set_flex_grow(s_pw_ta, 1);
    lv_obj_set_height(s_pw_ta, 42);
    lv_obj_set_style_bg_color(s_pw_ta, UI_COL_SURFACE, 0);
    lv_obj_set_style_text_color(s_pw_ta, UI_COL_TEXT, 0);
    lv_obj_set_style_text_font(s_pw_ta, &lv_font_montserrat_16, 0);
    lv_obj_set_style_border_color(s_pw_ta, UI_COL_ACCENT, 0);

    lv_obj_t *eye_btn = lv_button_create(in_row);
    lv_obj_set_size(eye_btn, 42, 42);
    lv_obj_set_style_radius(eye_btn, 8, 0);
    lv_obj_set_style_bg_color(eye_btn, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(eye_btn, 0, 0);
    lv_obj_add_event_cb(eye_btn, on_pw_eye_toggle, LV_EVENT_CLICKED, NULL);
    s_pw_eye_lbl = lv_label_create(eye_btn);
    lv_label_set_text(s_pw_eye_lbl, LV_SYMBOL_EYE_CLOSE);
    lv_obj_set_style_text_font(s_pw_eye_lbl, &lv_font_montserrat_16, 0);
    lv_obj_center(s_pw_eye_lbl);

    s_pw_conn_btn = lv_button_create(in_row);
    lv_obj_set_size(s_pw_conn_btn, 78, 42);
    lv_obj_set_style_radius(s_pw_conn_btn, 8, 0);
    lv_obj_set_style_bg_color(s_pw_conn_btn, UI_COL_TEAL, 0);
    lv_obj_set_style_shadow_width(s_pw_conn_btn, 0, 0);
    lv_obj_add_event_cb(s_pw_conn_btn, on_pw_submit, LV_EVENT_CLICKED, NULL);
    lv_obj_t *c_lbl = lv_label_create(s_pw_conn_btn);
    lv_label_set_text(c_lbl, "Join");
    lv_obj_set_style_text_font(c_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(c_lbl, UI_COL_BG, 0);
    lv_obj_center(c_lbl);

    /* Status / Spinner Row */
    lv_obj_t *st_row = lv_obj_create(s_pw_modal);
    ui_style_clean_container(st_row);
    lv_obj_set_width(st_row, LV_PCT(100));
    lv_obj_set_height(st_row, 28);
    lv_obj_set_flex_flow(st_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(st_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(st_row, 8, 0);

    s_pw_spin = lv_spinner_create(st_row);
    lv_spinner_set_anim_params(s_pw_spin, 900, 200);
    lv_obj_set_size(s_pw_spin, 24, 24);
    lv_obj_set_style_arc_width(s_pw_spin, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_pw_spin, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_pw_spin, UI_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_add_flag(s_pw_spin, LV_OBJ_FLAG_HIDDEN);

    s_pw_msg_lbl = lv_label_create(st_row);
    lv_label_set_text(s_pw_msg_lbl, "Enter password and tap Join");
    lv_obj_set_style_text_font(s_pw_msg_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(s_pw_msg_lbl, UI_COL_TEXT_DIM, 0);

    /* Full On-Screen LVGL Keyboard */
    s_pw_kb = lv_keyboard_create(s_pw_modal);
    lv_keyboard_set_textarea(s_pw_kb, s_pw_ta);
    lv_keyboard_set_mode(s_pw_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_set_width(s_pw_kb, LV_PCT(100));
    lv_obj_set_flex_grow(s_pw_kb, 1);
    lv_obj_set_style_min_height(s_pw_kb, landscape ? 160 : 210, 0);
    lv_obj_set_style_bg_color(s_pw_kb, UI_COL_SURFACE, 0);
    lv_obj_set_style_bg_color(s_pw_kb, UI_COL_SURFACE_ALT, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_pw_kb, UI_COL_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_pw_kb, &lv_font_montserrat_16, LV_PART_ITEMS);
    lv_obj_add_event_cb(s_pw_kb, on_pw_kb_event, LV_EVENT_ALL, NULL);

    lv_obj_move_foreground(s_pw_modal);
}

/* =========================================================================
 * Wi-Fi Subpage Actions & List Rendering
 * ========================================================================= */
static void on_ap_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    wifi_mgr_ap_info_t ap;
    bool ok = false;

    portENTER_CRITICAL(&s_bg_lock);
    if (idx >= 0 && (size_t)idx < s_scan_count) {
        ap = s_scan_aps[idx];
        ok = true;
    }
    portEXIT_CRITICAL(&s_bg_lock);

    if (!ok) {
        return;
    }

    if (!ap.secure) {
        /* Open network: connect directly */
        open_pw_modal(ap.ssid);
        start_wifi_connect(ap.ssid, "");
    } else {
        open_pw_modal(ap.ssid);
    }
}

static void populate_wifi_ap_list(void)
{
    if (!s_wifi_ap_list) {
        return;
    }
    lv_obj_clean(s_wifi_ap_list);

    wifi_mgr_ap_info_t aps[MAX_SCAN_APS];
    size_t count = 0;
    portENTER_CRITICAL(&s_bg_lock);
    count = s_scan_count;
    if (count > MAX_SCAN_APS) count = MAX_SCAN_APS;
    if (count > 0) {
        memcpy(aps, s_scan_aps, count * sizeof(wifi_mgr_ap_info_t));
    }
    portEXIT_CRITICAL(&s_bg_lock);

    if (count == 0) {
        lv_obj_t *lbl = lv_label_create(s_wifi_ap_list);
        lv_obj_set_width(lbl, LV_PCT(100));
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_label_set_text(lbl, "Tap 'Scan' to find\n2.4 GHz Wi-Fi networks");
        lv_obj_set_style_text_font(lbl, lv_jp_font_16(), 0);
        lv_obj_set_style_text_color(lbl, UI_COL_TEXT_DIM, 0);
        lv_obj_set_style_pad_top(lbl, 8, 0);
        return;
    }

    char cur_ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
    bool is_conn = wifi_mgr_is_connected();
    if (is_conn) {
        wifi_mgr_get_ssid(cur_ssid, sizeof(cur_ssid));
    }

    for (size_t i = 0; i < count; i++) {
        const wifi_mgr_ap_info_t *ap = &aps[i];
        bool active = (is_conn && cur_ssid[0] != '\0' && strcmp(cur_ssid, ap->ssid) == 0);

        lv_obj_t *row = lv_button_create(s_wifi_ap_list);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, 44);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, active ? UI_COL_TEAL_DARK : UI_COL_SURFACE_ALT, 0);
        lv_obj_set_style_border_width(row, active ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, UI_COL_TEAL, 0);
        lv_obj_set_style_pad_hor(row, 10, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_add_event_cb(row, on_ap_row_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *ssid_lbl = lv_label_create(row);
        lv_label_set_text(ssid_lbl, ap->ssid);
        lv_label_set_long_mode(ssid_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(ssid_lbl, 1);
        lv_obj_set_style_text_font(ssid_lbl, lv_jp_font_16(), 0);
        lv_obj_set_style_text_color(ssid_lbl, UI_COL_TEXT, 0);

        char meta[32];
        snprintf(meta, sizeof(meta), "%s%s %d",
                 active ? (LV_SYMBOL_OK " ") : "",
                 ap->secure ? "WPA" : "Open",
                 (int)ap->rssi);

        lv_obj_t *meta_lbl = lv_label_create(row);
        lv_label_set_text(meta_lbl, meta);
        lv_obj_set_style_text_font(meta_lbl, &lv_font_montserrat_14, 0);
        lv_color_t mc = (ap->rssi >= -65) ? UI_COL_TEAL :
                        (ap->rssi >= -78) ? UI_COL_AMBER : UI_COL_CORAL;
        lv_obj_set_style_text_color(meta_lbl, active ? UI_COL_TEAL : mc, 0);
    }
}

static void on_wifi_scan_click(lv_event_t *e)
{
    (void)e;
    start_wifi_scan();
}

static void on_wifi_forget_click(lv_event_t *e)
{
    (void)e;
    app_config_clear_wifi();
    esp_wifi_disconnect();
    ui_manager_show_toast_lvgl("Wi-Fi credentials cleared");
}

static void on_portal_switch(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool want = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (want) {
        esp_err_t err = wifi_portal_start();
        if (err != ESP_OK) {
            lv_obj_remove_state(sw, LV_STATE_CHECKED);
            ui_manager_show_toast_lvgl("Portal start failed");
        } else {
            ui_manager_show_toast_lvgl("SoftAP Portal started");
        }
    } else {
        wifi_portal_stop();
        ui_manager_show_toast_lvgl("SoftAP Portal stopped");
    }
}

/* =========================================================================
 * AC IPv4 On-Screen Numeric Keypad Modal
 * ========================================================================= */
static bool validate_ipv4_or_empty(const char *s)
{
    if (!s || s[0] == '\0') {
        return true; /* Empty clears AC IP */
    }
    int octets = 0;
    const char *p = s;
    while (*p != '\0') {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
        int val = 0;
        int digits = 0;
        while (isdigit((unsigned char)*p)) {
            val = val * 10 + (*p - '0');
            digits++;
            p++;
            if (digits > 3 || val > 255) {
                return false;
            }
        }
        octets++;
        if (*p == '.') {
            p++;
            if (*p == '\0') {
                return false;
            }
        } else if (*p != '\0') {
            return false;
        }
    }
    return (octets == 4);
}

static void close_ip_modal(void)
{
    if (s_ip_modal) {
        lv_obj_delete(s_ip_modal);
        s_ip_modal = NULL;
        s_ip_disp_lbl = NULL;
        s_ip_err_lbl = NULL;
    }
}

static void refresh_ip_modal_disp(void)
{
    if (s_ip_disp_lbl) {
        lv_label_set_text(s_ip_disp_lbl, s_ip_buf[0] ? s_ip_buf : "(Empty = Disabled)");
    }
    if (s_ip_err_lbl) {
        lv_label_set_text(s_ip_err_lbl, "");
    }
}

static void on_ip_key_click(lv_event_t *e)
{
    const char *key = (const char *)lv_event_get_user_data(e);
    if (!key) {
        return;
    }

    size_t len = strlen(s_ip_buf);
    if (strcmp(key, "CLR") == 0) {
        s_ip_buf[0] = '\0';
    } else if (strcmp(key, "BS") == 0) {
        if (len > 0) {
            s_ip_buf[len - 1] = '\0';
        }
    } else if (strcmp(key, "CANCEL") == 0) {
        close_ip_modal();
        return;
    } else if (strcmp(key, "SAVE") == 0) {
        if (!validate_ipv4_or_empty(s_ip_buf)) {
            if (s_ip_err_lbl) {
                lv_label_set_text(s_ip_err_lbl, "Invalid IPv4 (e.g. 192.168.1.50)");
            }
            return;
        }
        app_config_set_ac_ip(s_ip_buf);
        matter_controller_refresh_ac_ip();
        close_ip_modal();
        ui_manager_show_toast_lvgl(s_ip_buf[0] ? "AC IP saved" : "AC IP cleared");
        return;
    } else if (len + 1 < sizeof(s_ip_buf)) {
        s_ip_buf[len] = key[0];
        s_ip_buf[len + 1] = '\0';
    }

    refresh_ip_modal_disp();
}

static void open_ip_modal(void)
{
    close_ip_modal();

    s_ip_buf[0] = '\0';
    (void)app_config_get_ac_ip(s_ip_buf, sizeof(s_ip_buf));

    int w = 320, h = 480;
    display_drv_get_res(&w, &h);
    bool landscape = (w > h);

    s_ip_modal = lv_obj_create(lv_screen_active());
    ui_style_clean_container(s_ip_modal);
    lv_obj_set_size(s_ip_modal, w, h);
    lv_obj_set_pos(s_ip_modal, 0, 0);
    lv_obj_set_style_bg_color(s_ip_modal, UI_COL_BLACK, 0);
    lv_obj_set_style_bg_opa(s_ip_modal, LV_OPA_80, 0);
    lv_obj_remove_flag(s_ip_modal, LV_OBJ_FLAG_SCROLLABLE);

    int card_w = landscape ? 330 : (w - 24);
    int card_h = landscape ? (h - 16) : 390;

    lv_obj_t *card = lv_obj_create(s_ip_modal);
    ui_style_card(card);
    lv_obj_set_size(card, card_w, card_h);
    lv_obj_center(card);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 6, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, "ECHONET Lite AC IPv4");
    lv_obj_set_style_text_font(title, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(title, UI_COL_TEXT, 0);

    lv_obj_t *disp_box = lv_obj_create(card);
    ui_style_clean_container(disp_box);
    lv_obj_set_width(disp_box, LV_PCT(100));
    lv_obj_set_height(disp_box, 38);
    lv_obj_set_style_bg_color(disp_box, UI_COL_BG, 0);
    lv_obj_set_style_bg_opa(disp_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(disp_box, UI_COL_ACCENT, 0);
    lv_obj_set_style_border_width(disp_box, 1, 0);
    lv_obj_set_style_radius(disp_box, 8, 0);

    s_ip_disp_lbl = lv_label_create(disp_box);
    lv_obj_set_style_text_font(s_ip_disp_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_ip_disp_lbl, UI_COL_TEXT, 0);
    lv_obj_center(s_ip_disp_lbl);

    s_ip_err_lbl = lv_label_create(card);
    lv_label_set_text(s_ip_err_lbl, "");
    lv_obj_set_style_text_font(s_ip_err_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_ip_err_lbl, UI_COL_CORAL, 0);

    static const char *const k_rows[4][3] = {
        { "1", "2", "3" },
        { "4", "5", "6" },
        { "7", "8", "9" },
        { ".", "0", "BS" },
    };

    for (int r = 0; r < 4; r++) {
        lv_obj_t *row = lv_obj_create(card);
        ui_style_clean_container(row);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_flex_grow(row, 1);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 6, 0);

        for (int c = 0; c < 3; c++) {
            const char *k = k_rows[r][c];
            lv_obj_t *b = lv_button_create(row);
            lv_obj_set_flex_grow(b, 1);
            lv_obj_set_height(b, LV_PCT(100));
            lv_obj_set_style_radius(b, 8, 0);
            lv_obj_set_style_bg_color(b, UI_COL_SURFACE_ALT, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_add_event_cb(b, on_ip_key_click, LV_EVENT_CLICKED, (void *)k);

            lv_obj_t *l = lv_label_create(b);
            lv_label_set_text(l, (strcmp(k, "BS") == 0) ? LV_SYMBOL_BACKSPACE : k);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
            lv_obj_set_style_text_color(l, UI_COL_TEXT, 0);
            lv_obj_center(l);
        }
    }

    /* Action Row: Clear / Cancel / Save */
    lv_obj_t *act = lv_obj_create(card);
    ui_style_clean_container(act);
    lv_obj_set_width(act, LV_PCT(100));
    lv_obj_set_height(act, 40);
    lv_obj_set_flex_flow(act, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(act, 6, 0);

    static const char *const k_acts[3] = { "CLR", "CANCEL", "SAVE" };
    static const char *const k_act_lbls[3] = { "Clear", "Cancel", "Save" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_button_create(act);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_height(b, LV_PCT(100));
        lv_obj_set_style_radius(b, 8, 0);
        lv_obj_set_style_bg_color(b, (i == 2) ? UI_COL_TEAL : UI_COL_SURFACE_ALT, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_add_event_cb(b, on_ip_key_click, LV_EVENT_CLICKED, (void *)k_acts[i]);

        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, k_act_lbls[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(l, (i == 2) ? UI_COL_BG : UI_COL_TEXT, 0);
        lv_obj_center(l);
    }

    refresh_ip_modal_disp();
    lv_obj_move_foreground(s_ip_modal);
}

/* =========================================================================
 * Sonos / Display / Plugs Subpage Handlers
 * ========================================================================= */
static void on_sonos_select_room(lv_event_t *e) { (void)e; ui_manager_open_room_modal(); }
static void on_sonos_rescan(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_rescan_rooms();
    ui_manager_show_toast_lvgl("Scanning Sonos...");
}

static void on_sonos_grp_sw(lv_event_t *e)
{
    bool v = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    app_controller_cmd_set_group_vol(v);
}

static void on_sonos_shuf_sw(lv_event_t *e)
{
    bool v = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    app_controller_cmd_set_shuffle(v);
}

static void on_sonos_step_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int step = app_config_get_vol_step() + delta;
    if (step < 1) step = 1;
    if (step > 10) step = 10;
    app_config_set_vol_step(step);
    if (s_sonos_step_lbl) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d%%", step);
        lv_label_set_text(s_sonos_step_lbl, buf);
    }
}

static void on_rot_btn_click(lv_event_t *e)
{
    uint8_t rot = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    if (rot == display_drv_get_rotation()) {
        return;
    }
    ui_manager_apply_rotation_async(rot);
}

static void on_act_bri_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *sl = lv_event_get_target(e);
    int val = (int)lv_slider_get_value(sl);
    if (val < 10) val = 10;

    if (code == LV_EVENT_VALUE_CHANGED) {
        if (s_act_bri_lbl) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d%%", val);
            lv_label_set_text(s_act_bri_lbl, buf);
        }
        display_drv_set_backlight_pct((uint8_t)val, false);
    } else if (code == LV_EVENT_RELEASED) {
        app_config_set_active_brightness(val);
    }
}

static void on_dim_bri_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *sl = lv_event_get_target(e);
    int val = (int)lv_slider_get_value(sl);

    if (code == LV_EVENT_PRESSED || code == LV_EVENT_VALUE_CHANGED) {
        if (s_dim_bri_lbl) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d%%", val);
            lv_label_set_text(s_dim_bri_lbl, buf);
        }
        ui_manager_set_dim_preview(true, (uint8_t)val);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        app_config_set_play_brightness(val);
        ui_manager_set_dim_preview(false, 0);
    }
}

static void update_sleep_highlights(int cur_sec)
{
    for (int i = 0; i < 7; i++) {
        if (!s_sleep_btns[i]) continue;
        bool active = (k_sleep_opts[i] == cur_sec);
        lv_obj_set_style_bg_color(s_sleep_btns[i],
                                  active ? UI_COL_ACCENT : UI_COL_SURFACE_ALT, 0);
        lv_obj_t *ch = lv_obj_get_child(s_sleep_btns[i], 0);
        if (ch) {
            lv_obj_set_style_text_color(ch, active ? UI_COL_BG : UI_COL_TEXT, 0);
        }
    }
}

static void on_sleep_btn_click(lv_event_t *e)
{
    int sec = (int)(intptr_t)lv_event_get_user_data(e);
    app_config_set_sleep_sec(sec);
    update_sleep_highlights(sec);
}

static void on_edit_ac_ip_click(lv_event_t *e)
{
    (void)e;
    open_ip_modal();
}

/* =========================================================================
 * Subpage Switching & Builders
 * ========================================================================= */
static void select_subpage(settings_subpage_t page)
{
    if (page >= SET_PAGE_COUNT) {
        return;
    }
    s_cur_page = page;
    for (int i = 0; i < SET_PAGE_COUNT; i++) {
        bool active = ((settings_subpage_t)i == page);
        if (s_sub_pages[i]) {
            if (active) lv_obj_remove_flag(s_sub_pages[i], LV_OBJ_FLAG_HIDDEN);
            else        lv_obj_add_flag(s_sub_pages[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (s_sub_btns[i]) {
            lv_obj_set_style_bg_color(s_sub_btns[i],
                                      active ? UI_COL_ACCENT : UI_COL_SURFACE, 0);
        }
        if (s_sub_lbls[i]) {
            lv_obj_set_style_text_color(s_sub_lbls[i],
                                        active ? UI_COL_BG : UI_COL_TEXT_DIM, 0);
        }
    }
}

static void on_subtab_click(lv_event_t *e)
{
    settings_subpage_t page = (settings_subpage_t)(intptr_t)lv_event_get_user_data(e);
    select_subpage(page);
    ui_settings_update(ui_manager_get_snapshot(), true);
}

static lv_obj_t *make_setting_row(lv_obj_t *parent, const char *label_txt)
{
    lv_obj_t *row = lv_obj_create(parent);
    ui_style_card(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(row, 12, 0);
    lv_obj_set_style_pad_ver(row, 10, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, label_txt);
    lv_obj_set_style_text_font(lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(lbl, UI_COL_TEXT, 0);
    return row;
}

static lv_obj_t *make_col_container(lv_obj_t *parent, int grow_pct)
{
    lv_obj_t *col = lv_obj_create(parent);
    ui_style_clean_container(col);
    lv_obj_set_height(col, LV_PCT(100));
    lv_obj_set_flex_grow(col, grow_pct);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 6, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    return col;
}

static void build_wifi_subpage(lv_obj_t *p, bool landscape)
{
    lv_obj_t *left = p;
    lv_obj_t *right = p;
    if (landscape) {
        lv_obj_set_flex_flow(p, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(p, 8, 0);
        lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
        left = make_col_container(p, 42);
        right = make_col_container(p, 58);
    }

    /* Status & Action Card */
    lv_obj_t *card = lv_obj_create(left);
    ui_style_card(card);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 6, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_wifi_status_lbl = lv_label_create(card);
    lv_obj_set_width(s_wifi_status_lbl, LV_PCT(100));
    lv_label_set_text(s_wifi_status_lbl, "Wi-Fi: Not connected");
    lv_obj_set_style_text_font(s_wifi_status_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(s_wifi_status_lbl, UI_COL_TEXT, 0);

    lv_obj_t *btn_row = lv_obj_create(card);
    ui_style_clean_container(btn_row);
    lv_obj_set_width(btn_row, LV_PCT(100));
    lv_obj_set_height(btn_row, 36);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btn_row, 6, 0);

    s_wifi_scan_btn = lv_button_create(btn_row);
    lv_obj_set_flex_grow(s_wifi_scan_btn, 1);
    lv_obj_set_height(s_wifi_scan_btn, 34);
    lv_obj_set_style_radius(s_wifi_scan_btn, 8, 0);
    lv_obj_set_style_bg_color(s_wifi_scan_btn, UI_COL_ACCENT, 0);
    lv_obj_set_style_shadow_width(s_wifi_scan_btn, 0, 0);
    lv_obj_add_event_cb(s_wifi_scan_btn, on_wifi_scan_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(s_wifi_scan_btn);
    lv_label_set_text(sl, LV_SYMBOL_REFRESH " Scan");
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(sl, UI_COL_BG, 0);
    lv_obj_center(sl);

    s_wifi_scan_spin = lv_spinner_create(btn_row);
    lv_spinner_set_anim_params(s_wifi_scan_spin, 900, 200);
    lv_obj_set_size(s_wifi_scan_spin, 24, 24);
    lv_obj_set_style_arc_width(s_wifi_scan_spin, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_wifi_scan_spin, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_wifi_scan_spin, UI_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_add_flag(s_wifi_scan_spin, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *btn_fgt = lv_button_create(btn_row);
    lv_obj_set_size(btn_fgt, 70, 34);
    lv_obj_set_style_radius(btn_fgt, 8, 0);
    lv_obj_set_style_bg_color(btn_fgt, UI_COL_CORAL_DARK, 0);
    lv_obj_set_style_border_width(btn_fgt, 1, 0);
    lv_obj_set_style_border_color(btn_fgt, UI_COL_CORAL, 0);
    lv_obj_set_style_shadow_width(btn_fgt, 0, 0);
    lv_obj_add_event_cb(btn_fgt, on_wifi_forget_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *fl = lv_label_create(btn_fgt);
    lv_label_set_text(fl, "Forget");
    lv_obj_set_style_text_font(fl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(fl, UI_COL_TEXT, 0);
    lv_obj_center(fl);

    /* Optional SoftAP Web Portal Toggle */
    lv_obj_t *prow = make_setting_row(left, "SoftAP Portal");
    lv_obj_set_style_pad_ver(prow, 8, 0);
    s_portal_sw = lv_switch_create(prow);
    lv_obj_set_size(s_portal_sw, 46, 24);
    lv_obj_set_style_bg_color(s_portal_sw, UI_COL_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_portal_sw, on_portal_switch, LV_EVENT_VALUE_CHANGED, NULL);

    s_portal_info_lbl = lv_label_create(left);
    lv_obj_set_width(s_portal_info_lbl, LV_PCT(100));
    lv_label_set_text(s_portal_info_lbl, "");
    lv_obj_set_style_text_font(s_portal_info_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_portal_info_lbl, UI_COL_AMBER, 0);
    lv_obj_add_flag(s_portal_info_lbl, LV_OBJ_FLAG_HIDDEN);

    /* Scanned AP List (scrollable only if AP count exceeds height) */
    s_wifi_ap_list = lv_obj_create(right);
    ui_style_clean_container(s_wifi_ap_list);
    lv_obj_set_width(s_wifi_ap_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_wifi_ap_list, 1);
    lv_obj_set_flex_flow(s_wifi_ap_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_wifi_ap_list, 6, 0);
    lv_obj_set_scroll_dir(s_wifi_ap_list, LV_DIR_VER);
    if (!landscape) {
        lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    }

    populate_wifi_ap_list();
}

static void build_sonos_subpage(lv_obj_t *p, bool landscape)
{
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *left = p;
    lv_obj_t *right = p;
    if (landscape) {
        lv_obj_set_flex_flow(p, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(p, 8, 0);
        left = make_col_container(p, 1);
        right = make_col_container(p, 1);
    }

    /* Active Room Card */
    lv_obj_t *rcard = lv_obj_create(left);
    ui_style_card(rcard);
    lv_obj_set_width(rcard, LV_PCT(100));
    if (landscape) {
        lv_obj_set_flex_grow(rcard, 1);
        lv_obj_set_flex_align(rcard, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    } else {
        lv_obj_set_height(rcard, LV_SIZE_CONTENT);
    }
    lv_obj_set_style_pad_all(rcard, 12, 0);
    lv_obj_set_flex_flow(rcard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(rcard, 10, 0);
    lv_obj_remove_flag(rcard, LV_OBJ_FLAG_SCROLLABLE);

    s_sonos_room_lbl = lv_label_create(rcard);
    lv_obj_set_width(s_sonos_room_lbl, LV_PCT(100));
    lv_label_set_text(s_sonos_room_lbl, "Active Room: --");
    lv_obj_set_style_text_font(s_sonos_room_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(s_sonos_room_lbl, UI_COL_TEXT, 0);

    lv_obj_t *rbtns = lv_obj_create(rcard);
    ui_style_clean_container(rbtns);
    lv_obj_set_width(rbtns, LV_PCT(100));
    lv_obj_set_height(rbtns, 40);
    lv_obj_set_flex_flow(rbtns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(rbtns, 8, 0);

    lv_obj_t *b_sel = lv_button_create(rbtns);
    lv_obj_set_flex_grow(b_sel, 1);
    lv_obj_set_height(b_sel, 38);
    lv_obj_set_style_radius(b_sel, 8, 0);
    lv_obj_set_style_bg_color(b_sel, UI_COL_ACCENT, 0);
    lv_obj_set_style_shadow_width(b_sel, 0, 0);
    lv_obj_add_event_cb(b_sel, on_sonos_select_room, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bsl = lv_label_create(b_sel);
    lv_label_set_text(bsl, "Select Room");
    lv_obj_set_style_text_font(bsl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(bsl, UI_COL_BG, 0);
    lv_obj_center(bsl);

    lv_obj_t *b_res = lv_button_create(rbtns);
    lv_obj_set_size(b_res, 86, 38);
    lv_obj_set_style_radius(b_res, 8, 0);
    lv_obj_set_style_bg_color(b_res, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(b_res, 0, 0);
    lv_obj_add_event_cb(b_res, on_sonos_rescan, LV_EVENT_CLICKED, NULL);
    lv_obj_t *brl = lv_label_create(b_res);
    lv_label_set_text(brl, LV_SYMBOL_REFRESH " Scan");
    lv_obj_set_style_text_font(brl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(brl, UI_COL_TEXT, 0);
    lv_obj_center(brl);

    /* Group Volume Switch */
    lv_obj_t *g_row = make_setting_row(right, "Group Volume");
    s_sonos_grp_sw = lv_switch_create(g_row);
    lv_obj_set_size(s_sonos_grp_sw, 48, 26);
    lv_obj_set_style_bg_color(s_sonos_grp_sw, UI_COL_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_sonos_grp_sw, on_sonos_grp_sw, LV_EVENT_VALUE_CHANGED, NULL);

    /* Volume Step Stepper */
    lv_obj_t *st_row = make_setting_row(right, landscape ? "Volume\nStep" : "Volume Step");
    lv_obj_t *stp = lv_obj_create(st_row);
    ui_style_clean_container(stp);
    lv_obj_set_size(stp, LV_SIZE_CONTENT, 34);
    lv_obj_set_flex_flow(stp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(stp, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(stp, 4, 0);

    lv_obj_t *bm = lv_button_create(stp);
    lv_obj_set_size(bm, 34, 34);
    lv_obj_set_style_radius(bm, 8, 0);
    lv_obj_set_style_bg_color(bm, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(bm, 0, 0);
    lv_obj_add_event_cb(bm, on_sonos_step_delta, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    lv_obj_t *bml = lv_label_create(bm);
    lv_label_set_text(bml, LV_SYMBOL_MINUS);
    lv_obj_center(bml);

    s_sonos_step_lbl = lv_label_create(stp);
    char sbuf[16];
    snprintf(sbuf, sizeof(sbuf), "%d%%", app_config_get_vol_step());
    lv_label_set_text(s_sonos_step_lbl, sbuf);
    lv_obj_set_width(s_sonos_step_lbl, 38);
    lv_obj_set_style_text_align(s_sonos_step_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_sonos_step_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_sonos_step_lbl, UI_COL_TEXT, 0);

    lv_obj_t *bp = lv_button_create(stp);
    lv_obj_set_size(bp, 34, 34);
    lv_obj_set_style_radius(bp, 8, 0);
    lv_obj_set_style_bg_color(bp, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(bp, 0, 0);
    lv_obj_add_event_cb(bp, on_sonos_step_delta, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_t *bpl = lv_label_create(bp);
    lv_label_set_text(bpl, LV_SYMBOL_PLUS);
    lv_obj_center(bpl);

    /* Shuffle Switch */
    lv_obj_t *sh_row = make_setting_row(right, "Shuffle");
    s_sonos_shuf_sw = lv_switch_create(sh_row);
    lv_obj_set_size(s_sonos_shuf_sw, 48, 26);
    lv_obj_set_style_bg_color(s_sonos_shuf_sw, UI_COL_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_sonos_shuf_sw, on_sonos_shuf_sw, LV_EVENT_VALUE_CHANGED, NULL);

    if (landscape) {
        lv_obj_set_flex_grow(g_row, 1);
        lv_obj_set_flex_grow(st_row, 1);
        lv_obj_set_flex_grow(sh_row, 1);
    }
}

static void build_display_subpage(lv_obj_t *p, bool landscape)
{
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *left = p;
    lv_obj_t *right = p;
    if (landscape) {
        lv_obj_set_flex_flow(p, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(p, 8, 0);
        left = make_col_container(p, 1);
        right = make_col_container(p, 1);
    }

    /* Orientation 0/90/180/270 */
    lv_obj_t *rcard = lv_obj_create(left);
    ui_style_card(rcard);
    lv_obj_set_width(rcard, LV_PCT(100));
    lv_obj_set_height(rcard, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(rcard, 10, 0);
    lv_obj_set_style_pad_ver(rcard, 8, 0);
    lv_obj_set_flex_flow(rcard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(rcard, 6, 0);
    lv_obj_remove_flag(rcard, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *rlbl = lv_label_create(rcard);
    lv_label_set_text(rlbl, "Orientation");
    lv_obj_set_style_text_font(rlbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(rlbl, UI_COL_TEXT, 0);

    lv_obj_t *rrow = lv_obj_create(rcard);
    ui_style_clean_container(rrow);
    lv_obj_set_width(rrow, LV_PCT(100));
    lv_obj_set_height(rrow, 34);
    lv_obj_set_flex_flow(rrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(rrow, 5, 0);

    static const char *const k_rots[4] = { "0°", "90°", "180°", "270°" };
    uint8_t cur_rot = display_drv_get_rotation();
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_button_create(rrow);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_height(b, 34);
        lv_obj_set_style_radius(b, 8, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_style_bg_color(b, (cur_rot == i) ? UI_COL_ACCENT : UI_COL_SURFACE_ALT, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_add_event_cb(b, on_rot_btn_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, k_rots[i]);
        lv_obj_set_style_text_font(l, lv_jp_font_16(), 0);
        lv_obj_set_style_text_color(l, (cur_rot == i) ? UI_COL_BG : UI_COL_TEXT, 0);
        lv_obj_center(l);
        s_rot_btns[i] = b;
    }

    /* Active Brightness Slider (10..100%) */
    lv_obj_t *acard = lv_obj_create(right);
    ui_style_card(acard);
    lv_obj_set_width(acard, LV_PCT(100));
    lv_obj_set_height(acard, LV_SIZE_CONTENT);
    if (landscape) {
        lv_obj_set_flex_grow(acard, 1);
        lv_obj_set_flex_align(acard, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
    lv_obj_set_style_pad_hor(acard, 12, 0);
    lv_obj_set_style_pad_ver(acard, 8, 0);
    lv_obj_set_flex_flow(acard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(acard, 6, 0);
    lv_obj_remove_flag(acard, LV_OBJ_FLAG_SCROLLABLE);

    int act_bri = app_config_get_active_brightness();
    lv_obj_t *ahdr = lv_obj_create(acard);
    ui_style_clean_container(ahdr);
    lv_obj_set_width(ahdr, LV_PCT(100));
    lv_obj_set_height(ahdr, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ahdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ahdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *al1 = lv_label_create(ahdr);
    lv_label_set_text(al1, "Brightness");
    lv_obj_set_style_text_font(al1, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(al1, UI_COL_TEXT, 0);

    s_act_bri_lbl = lv_label_create(ahdr);
    lv_label_set_text_fmt(s_act_bri_lbl, "%d%%", act_bri);
    lv_obj_set_style_text_font(s_act_bri_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_act_bri_lbl, UI_COL_ACCENT, 0);

    s_act_bri_slider = lv_slider_create(acard);
    lv_slider_set_range(s_act_bri_slider, 10, 100);
    lv_slider_set_value(s_act_bri_slider, act_bri, LV_ANIM_OFF);
    lv_obj_set_width(s_act_bri_slider, LV_PCT(100));
    lv_obj_set_style_bg_color(s_act_bri_slider, UI_COL_SURFACE_ALT, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_act_bri_slider, UI_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_act_bri_slider, UI_COL_WHITE, LV_PART_KNOB);
    lv_obj_add_event_cb(s_act_bri_slider, on_act_bri_event, LV_EVENT_ALL, NULL);

    /* Playback Dim Brightness Slider (0..100% with live preview) */
    lv_obj_t *dcard = lv_obj_create(right);
    ui_style_card(dcard);
    lv_obj_set_width(dcard, LV_PCT(100));
    lv_obj_set_height(dcard, LV_SIZE_CONTENT);
    if (landscape) {
        lv_obj_set_flex_grow(dcard, 1);
        lv_obj_set_flex_align(dcard, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
    lv_obj_set_style_pad_hor(dcard, 12, 0);
    lv_obj_set_style_pad_ver(dcard, 8, 0);
    lv_obj_set_flex_flow(dcard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(dcard, 6, 0);
    lv_obj_remove_flag(dcard, LV_OBJ_FLAG_SCROLLABLE);

    int dim_bri = app_config_get_play_brightness();
    lv_obj_t *dhdr = lv_obj_create(dcard);
    ui_style_clean_container(dhdr);
    lv_obj_set_width(dhdr, LV_PCT(100));
    lv_obj_set_height(dhdr, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(dhdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dhdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *dl1 = lv_label_create(dhdr);
    lv_label_set_text(dl1, "Dim Level");
    lv_obj_set_style_text_font(dl1, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(dl1, UI_COL_TEXT, 0);

    s_dim_bri_lbl = lv_label_create(dhdr);
    lv_label_set_text_fmt(s_dim_bri_lbl, "%d%%", dim_bri);
    lv_obj_set_style_text_font(s_dim_bri_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_dim_bri_lbl, UI_COL_ACCENT, 0);

    s_dim_bri_slider = lv_slider_create(dcard);
    lv_slider_set_range(s_dim_bri_slider, 0, 100);
    lv_slider_set_value(s_dim_bri_slider, dim_bri, LV_ANIM_OFF);
    lv_obj_set_width(s_dim_bri_slider, LV_PCT(100));
    lv_obj_set_style_bg_color(s_dim_bri_slider, UI_COL_SURFACE_ALT, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_dim_bri_slider, UI_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_dim_bri_slider, UI_COL_WHITE, LV_PART_KNOB);
    lv_obj_add_event_cb(s_dim_bri_slider, on_dim_bri_event, LV_EVENT_ALL, NULL);

    /* Auto-Sleep Timeout */
    lv_obj_t *scard = lv_obj_create(left);
    ui_style_card(scard);
    lv_obj_set_width(scard, LV_PCT(100));
    lv_obj_set_height(scard, LV_SIZE_CONTENT);
    if (landscape) {
        lv_obj_set_flex_grow(scard, 1);
    }
    lv_obj_set_style_pad_hor(scard, 10, 0);
    lv_obj_set_style_pad_ver(scard, 8, 0);
    lv_obj_set_flex_flow(scard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(scard, 6, 0);
    lv_obj_remove_flag(scard, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *slbl = lv_label_create(scard);
    lv_label_set_text(slbl, "Auto-Sleep");
    lv_obj_set_style_text_font(slbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(slbl, UI_COL_TEXT, 0);

    lv_obj_t *sgrid = lv_obj_create(scard);
    ui_style_clean_container(sgrid);
    lv_obj_set_width(sgrid, LV_PCT(100));
    lv_obj_set_height(sgrid, LV_SIZE_CONTENT);
    if (landscape) {
        /* Explicit 2-row x 4-col grid so '5m' never wraps to a 3rd row */
        lv_obj_set_flex_flow(sgrid, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(sgrid, 6, 0);

        lv_obj_t *row_top = lv_obj_create(sgrid);
        ui_style_clean_container(row_top);
        lv_obj_set_width(row_top, LV_PCT(100));
        lv_obj_set_height(row_top, 32);
        lv_obj_set_flex_flow(row_top, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row_top, 4, 0);

        lv_obj_t *row_bot = lv_obj_create(sgrid);
        ui_style_clean_container(row_bot);
        lv_obj_set_width(row_bot, LV_PCT(100));
        lv_obj_set_height(row_bot, 32);
        lv_obj_set_flex_flow(row_bot, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row_bot, 4, 0);

        for (int i = 0; i < 7; i++) {
            lv_obj_t *rparent = (i < 4) ? row_top : row_bot;
            lv_obj_t *b = lv_button_create(rparent);
            lv_obj_set_flex_grow(b, 1);
            lv_obj_set_height(b, 32);
            lv_obj_set_style_radius(b, 8, 0);
            lv_obj_set_style_pad_all(b, 0, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_add_event_cb(b, on_sleep_btn_click, LV_EVENT_CLICKED, (void *)(intptr_t)k_sleep_opts[i]);

            lv_obj_t *l = lv_label_create(b);
            lv_label_set_text(l, k_sleep_names[i]);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
            lv_obj_center(l);
            s_sleep_btns[i] = b;
        }
    } else {
        lv_obj_set_flex_flow(sgrid, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_style_pad_row(sgrid, 6, 0);
        lv_obj_set_style_pad_column(sgrid, 5, 0);

        for (int i = 0; i < 7; i++) {
            lv_obj_t *b = lv_button_create(sgrid);
            lv_obj_set_size(b, 62, 32);
            lv_obj_set_style_radius(b, 8, 0);
            lv_obj_set_style_pad_all(b, 0, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_add_event_cb(b, on_sleep_btn_click, LV_EVENT_CLICKED, (void *)(intptr_t)k_sleep_opts[i]);

            lv_obj_t *l = lv_label_create(b);
            lv_label_set_text(l, k_sleep_names[i]);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
            lv_obj_center(l);
            s_sleep_btns[i] = b;
        }
    }
    update_sleep_highlights(app_config_get_sleep_sec());
}

static void build_plugs_subpage(lv_obj_t *p, bool landscape)
{
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *left = p;
    lv_obj_t *right = p;
    if (landscape) {
        lv_obj_set_flex_flow(p, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(p, 8, 0);
        left = make_col_container(p, 1);
        right = make_col_container(p, 1);
    }

    /* Node 1 Info */
    lv_obj_t *c1 = lv_obj_create(left);
    ui_style_card(c1);
    lv_obj_set_width(c1, LV_PCT(100));
    lv_obj_set_height(c1, LV_SIZE_CONTENT);
    if (landscape) lv_obj_set_flex_grow(c1, 1);
    lv_obj_set_style_pad_hor(c1, 10, 0);
    lv_obj_set_style_pad_ver(c1, 8, 0);
    lv_obj_set_flex_flow(c1, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c1, 4, 0);
    lv_obj_remove_flag(c1, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t1 = lv_label_create(c1);
    lv_obj_set_width(t1, LV_PCT(100));
    lv_label_set_long_mode(t1, LV_LABEL_LONG_WRAP);
    lv_label_set_text(t1, landscape ? "Node 1: Mac Pro\n(ON Only)" : "Node 1: Mac Pro (ON Only)");
    lv_obj_set_style_text_font(t1, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(t1, UI_COL_AMBER, 0);

    s_plug1_info_lbl = lv_label_create(c1);
    lv_obj_set_width(s_plug1_info_lbl, LV_PCT(100));
    lv_label_set_long_mode(s_plug1_info_lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_plug1_info_lbl, "--");
    lv_obj_set_style_text_font(s_plug1_info_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_plug1_info_lbl, UI_COL_TEXT_DIM, 0);

    /* Node 2 Info */
    lv_obj_t *c2 = lv_obj_create(left);
    ui_style_card(c2);
    lv_obj_set_width(c2, LV_PCT(100));
    lv_obj_set_height(c2, LV_SIZE_CONTENT);
    if (landscape) lv_obj_set_flex_grow(c2, 1);
    lv_obj_set_style_pad_hor(c2, 10, 0);
    lv_obj_set_style_pad_ver(c2, 8, 0);
    lv_obj_set_flex_flow(c2, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c2, 4, 0);
    lv_obj_remove_flag(c2, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t2 = lv_label_create(c2);
    lv_obj_set_width(t2, LV_PCT(100));
    lv_label_set_long_mode(t2, LV_LABEL_LONG_WRAP);
    lv_label_set_text(t2, landscape ? "Node 2: Circulator\n(ON/OFF + AC)" : "Node 2: Circulator (ON/OFF + AC)");
    lv_obj_set_style_text_font(t2, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(t2, UI_COL_TEAL, 0);

    s_plug2_info_lbl = lv_label_create(c2);
    lv_obj_set_width(s_plug2_info_lbl, LV_PCT(100));
    lv_label_set_long_mode(s_plug2_info_lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_plug2_info_lbl, "--");
    lv_obj_set_style_text_font(s_plug2_info_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_plug2_info_lbl, UI_COL_TEXT_DIM, 0);

    /* ECHONET Lite AC IP Entry Card */
    lv_obj_t *c3 = lv_obj_create(right);
    ui_style_card(c3);
    lv_obj_set_width(c3, LV_PCT(100));
    lv_obj_set_height(c3, LV_SIZE_CONTENT);
    if (landscape) {
        lv_obj_set_flex_grow(c3, 1);
        lv_obj_set_flex_align(c3, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    }
    lv_obj_set_style_pad_hor(c3, 10, 0);
    lv_obj_set_style_pad_ver(c3, 10, 0);
    lv_obj_set_flex_flow(c3, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c3, 10, 0);
    lv_obj_remove_flag(c3, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ac_row = lv_obj_create(c3);
    ui_style_clean_container(ac_row);
    lv_obj_set_width(ac_row, LV_PCT(100));
    lv_obj_set_height(ac_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ac_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ac_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *ac_col = lv_obj_create(ac_row);
    ui_style_clean_container(ac_col);
    lv_obj_set_flex_grow(ac_col, 1);
    lv_obj_set_height(ac_col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ac_col, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *act = lv_label_create(ac_col);
    lv_obj_set_width(act, LV_PCT(100));
    lv_label_set_text(act, landscape ? "AC IP\n(ECHONET)" : "AC IP (ECHONET)");
    lv_obj_set_style_text_font(act, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(act, UI_COL_TEXT, 0);

    s_ac_ip_lbl = lv_label_create(ac_col);
    lv_obj_set_width(s_ac_ip_lbl, LV_PCT(100));
    lv_label_set_text(s_ac_ip_lbl, "Unset");
    lv_obj_set_style_text_font(s_ac_ip_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_ac_ip_lbl, UI_COL_ACCENT, 0);

    lv_obj_t *b_ed = lv_button_create(ac_row);
    lv_obj_set_size(b_ed, 72, 36);
    lv_obj_set_style_radius(b_ed, 8, 0);
    lv_obj_set_style_bg_color(b_ed, UI_COL_ACCENT, 0);
    lv_obj_set_style_shadow_width(b_ed, 0, 0);
    lv_obj_add_event_cb(b_ed, on_edit_ac_ip_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bel = lv_label_create(b_ed);
    lv_label_set_text(bel, "Edit IP");
    lv_obj_set_style_text_font(bel, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(bel, UI_COL_BG, 0);
    lv_obj_center(bel);

    s_ac_stat_lbl = lv_label_create(c3);
    lv_obj_set_width(s_ac_stat_lbl, LV_PCT(100));
    lv_label_set_long_mode(s_ac_stat_lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_ac_stat_lbl, "Monitor: Stopped");
    lv_obj_set_style_text_font(s_ac_stat_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_ac_stat_lbl, UI_COL_TEXT_DIM, 0);
}

static void build_info_subpage(lv_obj_t *p, bool landscape)
{
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(p);
    ui_style_card(card);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, landscape ? LV_PCT(100) : LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_set_flex_flow(card, landscape ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_column(card, 12, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_info_left_lbl = lv_label_create(card);
    if (landscape) {
        lv_obj_set_flex_grow(s_info_left_lbl, 1);
    } else {
        lv_obj_set_width(s_info_left_lbl, LV_PCT(100));
    }
    lv_label_set_text(s_info_left_lbl, "Loading...");
    lv_obj_set_style_text_font(s_info_left_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(s_info_left_lbl, UI_COL_TEXT, 0);

    if (landscape) {
        s_info_right_lbl = lv_label_create(card);
        lv_obj_set_flex_grow(s_info_right_lbl, 1);
        lv_label_set_text(s_info_right_lbl, "");
        lv_obj_set_style_text_font(s_info_right_lbl, lv_jp_font_16(), 0);
        lv_obj_set_style_text_color(s_info_right_lbl, UI_COL_TEXT, 0);
    } else {
        s_info_right_lbl = NULL;
    }
}

/* =========================================================================
 * Public Lifecycle
 * ========================================================================= */
void ui_settings_create(lv_obj_t *parent, int w, int h)
{
    bool landscape = (w > h);

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(parent, 8, 0);
    lv_obj_set_style_pad_row(parent, 8, 0);

    /* Top Sub-Category Selector Bar */
    lv_obj_t *bar = lv_obj_create(parent);
    ui_style_clean_container(bar);
    lv_obj_set_width(bar, LV_PCT(100));
    lv_obj_set_height(bar, 36);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(bar, 4, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    static const char *const k_tabs[SET_PAGE_COUNT] = {
        "Wi-Fi", "Sonos", "Disp", "Plugs", "Info"
    };

    for (int i = 0; i < SET_PAGE_COUNT; i++) {
        lv_obj_t *b = lv_button_create(bar);
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_height(b, 34);
        lv_obj_set_style_radius(b, 8, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_add_event_cb(b, on_subtab_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, k_tabs[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);

        s_sub_btns[i] = b;
        s_sub_lbls[i] = l;
    }

    /* Non-scrolling Sub-Pages (only Wi-Fi AP list scrolls when crowded) */
    for (int i = 0; i < SET_PAGE_COUNT; i++) {
        lv_obj_t *sp = lv_obj_create(parent);
        ui_style_clean_container(sp);
        lv_obj_set_width(sp, LV_PCT(100));
        lv_obj_set_flex_grow(sp, 1);
        lv_obj_set_flex_flow(sp, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(sp, 6, 0);
        lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
        s_sub_pages[i] = sp;
    }

    build_wifi_subpage(s_sub_pages[SET_PAGE_WIFI], landscape);
    build_sonos_subpage(s_sub_pages[SET_PAGE_SONOS], landscape);
    build_display_subpage(s_sub_pages[SET_PAGE_DISPLAY], landscape);
    build_plugs_subpage(s_sub_pages[SET_PAGE_PLUGS], landscape);
    build_info_subpage(s_sub_pages[SET_PAGE_INFO], landscape);

    select_subpage(s_cur_page);
}

void ui_settings_destroy(void)
{
    close_pw_modal();
    close_ip_modal();
    for (int i = 0; i < SET_PAGE_COUNT; i++) {
        s_sub_btns[i] = NULL;
        s_sub_lbls[i] = NULL;
        s_sub_pages[i] = NULL;
    }
    s_wifi_status_lbl = NULL;
    s_wifi_scan_btn = NULL;
    s_wifi_scan_spin = NULL;
    s_wifi_ap_list = NULL;
    s_portal_sw = NULL;
    s_portal_info_lbl = NULL;
    s_sonos_room_lbl = NULL;
    s_sonos_grp_sw = NULL;
    s_sonos_shuf_sw = NULL;
    s_sonos_step_lbl = NULL;
    for (int i = 0; i < 4; i++) s_rot_btns[i] = NULL;
    s_act_bri_slider = NULL;
    s_act_bri_lbl = NULL;
    s_dim_bri_slider = NULL;
    s_dim_bri_lbl = NULL;
    for (int i = 0; i < 7; i++) s_sleep_btns[i] = NULL;
    s_plug1_info_lbl = NULL;
    s_plug2_info_lbl = NULL;
    s_ac_ip_lbl = NULL;
    s_ac_stat_lbl = NULL;
    s_info_left_lbl = NULL;
    s_info_right_lbl = NULL;
}

void ui_settings_open_wifi_page(void)
{
    select_subpage(SET_PAGE_WIFI);
    s_first_boot_scan_pending = true;
}

int ui_settings_get_subpage(void)
{
    return (int)s_cur_page;
}

void ui_settings_set_subpage(int page)
{
    if (page >= 0 && page < SET_PAGE_COUNT) {
        select_subpage((settings_subpage_t)page);
        ui_settings_update(ui_manager_get_snapshot(), true);
    }
}

bool ui_settings_has_modal_open(void)
{
    return (s_pw_modal != NULL || s_ip_modal != NULL);
}

void ui_settings_update(const app_state_snapshot_t *snap, bool force)
{
    if (!snap || !s_sub_pages[0]) {
        return;
    }

    if (s_first_boot_scan_pending) {
        s_first_boot_scan_pending = false;
        start_wifi_scan();
    }

    /* 1. Poll completion of background Wi-Fi Scan */
    bool scan_done = false;
    esp_err_t scan_err = ESP_OK;
    portENTER_CRITICAL(&s_bg_lock);
    if (s_scan_done_flag) {
        scan_done = true;
        scan_err = s_scan_err;
        s_scan_done_flag = false;
    }
    portEXIT_CRITICAL(&s_bg_lock);

    if (scan_done) {
        if (s_wifi_scan_spin) {
            lv_obj_add_flag(s_wifi_scan_spin, LV_OBJ_FLAG_HIDDEN);
        }
        if (scan_err != ESP_OK) {
            ui_manager_show_toast_lvgl("Wi-Fi scan failed");
        }
        populate_wifi_ap_list();
    }

    /* 2. Poll completion of background Wi-Fi Live Connect */
    bool conn_done = false;
    esp_err_t conn_err = ESP_OK;
    portENTER_CRITICAL(&s_bg_lock);
    if (s_conn_done_flag) {
        conn_done = true;
        conn_err = s_conn_err;
        s_conn_done_flag = false;
    }
    portEXIT_CRITICAL(&s_bg_lock);

    if (conn_done) {
        if (conn_err == ESP_OK) {
            close_pw_modal();
            ui_manager_show_toast_lvgl("Wi-Fi connected & saved!");
            app_controller_notify_wifi_reconfigured();
            populate_wifi_ap_list();
            force = true;
        } else {
            uint8_t reason = wifi_mgr_get_last_disconnect_reason();
            wifi_mgr_state_t wst = wifi_mgr_get_state();
            char err_msg[64];
            if (wst == WIFI_MGR_STATE_AUTH_FAILED) {
                snprintf(err_msg, sizeof(err_msg), "Auth failed (wrong password? r=%u)", (unsigned)reason);
            } else if (conn_err == ESP_ERR_TIMEOUT) {
                snprintf(err_msg, sizeof(err_msg), "Connection timeout (r=%u)", (unsigned)reason);
            } else {
                snprintf(err_msg, sizeof(err_msg), "Connect failed (%s)", esp_err_to_name(conn_err));
            }
            if (s_pw_modal) {
                if (s_pw_spin) lv_obj_add_flag(s_pw_spin, LV_OBJ_FLAG_HIDDEN);
                if (s_pw_conn_btn) lv_obj_remove_state(s_pw_conn_btn, LV_STATE_DISABLED);
                if (s_pw_kb) lv_obj_remove_flag(s_pw_kb, LV_OBJ_FLAG_HIDDEN);
                if (s_pw_msg_lbl) {
                    lv_label_set_text(s_pw_msg_lbl, err_msg);
                    lv_obj_set_style_text_color(s_pw_msg_lbl, UI_COL_CORAL, 0);
                }
            } else {
                ui_manager_show_toast_lvgl(err_msg);
            }
        }
    }

    if (!force) {
        return;
    }

    /* 3. Refresh currently visible subpage */
    if (s_cur_page == SET_PAGE_WIFI) {
        if (s_wifi_status_lbl) {
            char ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
            wifi_mgr_get_ssid(ssid, sizeof(ssid));
            if (snap->wifi_connected) {
                lv_label_set_text_fmt(s_wifi_status_lbl,
                                      LV_SYMBOL_WIFI " %s\nIP: %s\n%d dBm",
                                      ssid[0] ? ssid : "Connected", snap->ip, snap->rssi);
                lv_obj_set_style_text_color(s_wifi_status_lbl, UI_COL_TEAL, 0);
            } else {
                char buf[64];
                if (ssid[0] != '\0') {
                    snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " Disconnected (%s)", ssid);
                } else {
                    snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " Disconnected");
                }
                lv_label_set_text(s_wifi_status_lbl, buf);
                lv_obj_set_style_text_color(s_wifi_status_lbl, UI_COL_TEXT_DIM, 0);
            }
        }
        bool p_run = wifi_portal_is_running();
        if (s_portal_sw) {
            if (p_run) lv_obj_add_state(s_portal_sw, LV_STATE_CHECKED);
            else       lv_obj_remove_state(s_portal_sw, LV_STATE_CHECKED);
        }
        if (s_portal_info_lbl) {
            if (p_run) {
                lv_label_set_text_fmt(s_portal_info_lbl, "AP: %s  http://%s/",
                                      wifi_portal_get_ssid(), wifi_portal_get_ip());
                lv_obj_remove_flag(s_portal_info_lbl, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_portal_info_lbl, LV_OBJ_FLAG_HIDDEN);
            }
        }
    } else if (s_cur_page == SET_PAGE_SONOS) {
        if (s_sonos_room_lbl) {
            if (snap->active_room_idx >= 0 && snap->active_room_idx < snap->room_count) {
                lv_label_set_text_fmt(s_sonos_room_lbl, "Active: %s (%d rooms)",
                                      snap->rooms[snap->active_room_idx].room_name,
                                      snap->room_count);
            } else {
                lv_label_set_text_fmt(s_sonos_room_lbl, "Active: None (%d rooms)", snap->room_count);
            }
        }
        if (s_sonos_grp_sw) {
            if (snap->group_vol) lv_obj_add_state(s_sonos_grp_sw, LV_STATE_CHECKED);
            else                 lv_obj_remove_state(s_sonos_grp_sw, LV_STATE_CHECKED);
        }
        if (s_sonos_shuf_sw) {
            if (snap->shuffle) lv_obj_add_state(s_sonos_shuf_sw, LV_STATE_CHECKED);
            else               lv_obj_remove_state(s_sonos_shuf_sw, LV_STATE_CHECKED);
        }
    } else if (s_cur_page == SET_PAGE_PLUGS) {
        matter_plug_target_t t1 = {0}, t2 = {0};
        matter_controller_get_plug_target(MATTER_PLUG_NODE1_MACPRO, &t1);
        matter_controller_get_plug_target(MATTER_PLUG_NODE2_CIRCULATOR, &t2);
        int cur_w = 320, cur_h = 480;
        display_drv_get_res(&cur_w, &cur_h);
        bool land = (cur_w > cur_h);

        if (s_plug1_info_lbl) {
            if (t1.valid) {
                char p1buf[64];
                snprintf(p1buf, sizeof(p1buf),
                         land ? "Node: 0x%" PRIX64 "  EP: %u\n[OFF DISABLED]"
                              : "Node: 0x%" PRIX64 "  EP: %u  [OFF DISABLED]",
                         t1.node_id, (unsigned)t1.endpoint_id);
                lv_label_set_text(s_plug1_info_lbl, p1buf);
            } else {
                lv_label_set_text(s_plug1_info_lbl, "Unpaired");
            }
        }
        if (s_plug2_info_lbl) {
            if (t2.valid) {
                char p2buf[64];
                snprintf(p2buf, sizeof(p2buf),
                         land ? "Node: 0x%" PRIX64 "  EP: %u\n[ON / OFF]"
                              : "Node: 0x%" PRIX64 "  EP: %u  [ON / OFF]",
                         t2.node_id, (unsigned)t2.endpoint_id);
                lv_label_set_text(s_plug2_info_lbl, p2buf);
            } else {
                lv_label_set_text(s_plug2_info_lbl, "Unpaired");
            }
        }
        if (s_ac_ip_lbl) {
            char ip[APP_CONFIG_AC_IP_MAX_LEN] = {0};
            if (app_config_get_ac_ip(ip, sizeof(ip)) == ESP_OK && ip[0] != '\0') {
                lv_label_set_text(s_ac_ip_lbl, ip);
            } else {
                lv_label_set_text(s_ac_ip_lbl, "Unset");
            }
        }
        if (s_ac_stat_lbl) {
            bool run = matter_controller_is_ac_monitor_running();
            int st = matter_controller_get_ac_power_state();
            const char *st_s = (st == 1) ? "ON" : (st == 0) ? "OFF" : "Unknown";
            lv_label_set_text_fmt(s_ac_stat_lbl,
                                  land ? "Monitor: %s\nAC State: %s"
                                       : "Monitor: %s  |  AC State: %s",
                                  run ? "Running" : "Stopped", st_s);
        }
    } else if (s_cur_page == SET_PAGE_INFO && s_info_left_lbl) {
        char ssid[APP_CONFIG_SSID_MAX_LEN] = {0};
        char mac[20] = {0};
        wifi_mgr_get_ssid(ssid, sizeof(ssid));
        wifi_mgr_get_mac(mac, sizeof(mac));

        uint32_t art_hits = 0, art_fetches = 0, art_errs = 0;
        artwork_mgr_get_stats(&art_hits, &art_fetches, &art_errs);

        size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
        size_t int_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024;
        size_t ps_free  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;

        uint64_t up_s = (uint64_t)(esp_timer_get_time() / 1000000ULL);
        unsigned up_h = (unsigned)(up_s / 3600ULL);
        unsigned up_m = (unsigned)((up_s % 3600ULL) / 60ULL);
        unsigned up_sec = (unsigned)(up_s % 60ULL);

        const char *room_name = "None";
        const char *coord_ip = "--";
        if (snap->active_room_idx >= 0 && snap->active_room_idx < snap->room_count) {
            room_name = snap->rooms[snap->active_room_idx].room_name;
            coord_ip = snap->rooms[snap->active_room_idx].coordinator_ip;
        }

        matter_plug_target_t t1 = {0}, t2 = {0};
        matter_controller_get_plug_target(MATTER_PLUG_NODE1_MACPRO, &t1);
        matter_controller_get_plug_target(MATTER_PLUG_NODE2_CIRCULATOR, &t2);

        if (s_info_right_lbl) {
            char lbuf[256], rbuf[256];
            snprintf(lbuf, sizeof(lbuf),
                     "Wi-Fi: %s\n"
                     "IP: %s\n"
                     "RSSI: %d dBm\n"
                     "MAC: %s\n"
                     "Sonos: %s (%d)\n"
                     "Coord: %s",
                     snap->wifi_connected ? (ssid[0] ? ssid : "OK") : "Offline",
                     snap->ip,
                     snap->rssi,
                     mac,
                     room_name, snap->room_count,
                     coord_ip);
            snprintf(rbuf, sizeof(rbuf),
                     "SRAM: %u / min %u KB\n"
                     "PSRAM: %u KB free\n"
                     "Art: %uh / %uf / %ue\n"
                     "N1: %s  N2: %s\n"
                     "AC: %s\n"
                     "Up: %uh %02um %02us",
                     (unsigned)int_free, (unsigned)int_min,
                     (unsigned)ps_free,
                     (unsigned)art_hits, (unsigned)art_fetches, (unsigned)art_errs,
                     t1.valid ? "OK" : "--",
                     t2.valid ? "OK" : "--",
                     matter_controller_is_ac_monitor_running() ? "Run" : "Off",
                     up_h, up_m, up_sec);
            lv_label_set_text(s_info_left_lbl, lbuf);
            lv_label_set_text(s_info_right_lbl, rbuf);
        } else {
            char buf[512];
            snprintf(buf, sizeof(buf),
                     "Wi-Fi: %s\n"
                     "IP: %s  (%d dBm)\n"
                     "MAC: %s\n"
                     "Sonos: %s (%d rms)\n"
                     "Coord: %s\n"
                     "SRAM: %u KB (min %u KB)\n"
                     "PSRAM: %u KB free\n"
                     "Art: %u hits / %u fetch / %u err\n"
                     "Plugs: N1=%s  N2=%s  AC=%s\n"
                     "Up: %uh %02um %02us",
                     snap->wifi_connected ? (ssid[0] ? ssid : "OK") : "Offline",
                     snap->ip, snap->rssi,
                     mac,
                     room_name, snap->room_count,
                     coord_ip,
                     (unsigned)int_free, (unsigned)int_min,
                     (unsigned)ps_free,
                     (unsigned)art_hits, (unsigned)art_fetches, (unsigned)art_errs,
                     t1.valid ? "OK" : "--",
                     t2.valid ? "OK" : "--",
                     matter_controller_is_ac_monitor_running() ? "Run" : "Off",
                     up_h, up_m, up_sec);
            lv_label_set_text(s_info_left_lbl, buf);
        }
    }
}
