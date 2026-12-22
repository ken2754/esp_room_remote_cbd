#include "ui_internal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "app_config.h"
#include "app_controller.h"
#include "artwork_mgr.h"
#include "lv_jp_font.h"

static const char *TAG = "ui_nowplay";

/* Dedicated UI-owned PSRAM canvas for tear-free LVGL artwork display */
static uint16_t *s_ui_art_buf = NULL;
static lv_image_dsc_t s_art_dsc;

/* Gradients (static so LVGL pointers remain valid across redraws) */
static lv_grad_dsc_t s_grad_top;
static lv_grad_dsc_t s_grad_dim_top;
static lv_grad_dsc_t s_grad_bottom;
static lv_grad_dsc_t s_grad_dim;
static bool s_grads_inited = false;

/* Widget handles */
static lv_obj_t *s_bg_img = NULL;
static lv_obj_t *s_top_bar = NULL;
static lv_obj_t *s_room_btn = NULL;
static lv_obj_t *s_room_lbl = NULL;
static lv_obj_t *s_grp_btn = NULL;
static lv_obj_t *s_grp_lbl = NULL;
static lv_obj_t *s_wifi_lbl = NULL;
static lv_obj_t *s_tap_zone = NULL;

static lv_obj_t *s_ctrl_panel = NULL;
static lv_obj_t *s_title_lbl = NULL;
static lv_obj_t *s_artist_lbl = NULL;
static lv_obj_t *s_shuf_btn = NULL;
static lv_obj_t *s_shuf_lbl = NULL;
static lv_obj_t *s_play_btn = NULL;
static lv_obj_t *s_play_lbl = NULL;
static lv_obj_t *s_mute_btn = NULL;
static lv_obj_t *s_mute_lbl = NULL;
static lv_obj_t *s_vol_slider = NULL;
static lv_obj_t *s_vol_lbl = NULL;

/* Minimal pure-artwork overlay (used in DISP_DIM sleep & user tap-to-hide) */
static lv_obj_t *s_dim_top_bar = NULL;
static lv_obj_t *s_dim_date_lbl = NULL;
static lv_obj_t *s_dim_time_lbl = NULL;
static lv_obj_t *s_dim_ampm_lbl = NULL;
static lv_obj_t *s_dim_overlay = NULL;
static lv_obj_t *s_dim_title_lbl = NULL;
static lv_obj_t *s_dim_artist_lbl = NULL;

/* Cached state to minimize unnecessary redraws */
static bool s_dim_mode = false;
static bool s_ambient_manual = false;
static bool s_is_landscape = false;
static bool s_vol_dragging = false;
static bool s_last_group_vol = false;
static char s_cached_title[128] = {0};
static char s_cached_artist[200] = {0};
static char s_cached_room[80] = {0};
static char s_cached_date[40] = {0};
static char s_cached_time[16] = {0};
static char s_cached_ampm[4] = {0};

static void update_dim_clock_labels(bool force)
{
    if (!s_dim_date_lbl || !s_dim_time_lbl || !s_dim_ampm_lbl) {
        return;
    }

    time_t now = 0;
    struct tm tm_now;
    time(&now);
    localtime_r(&now, &tm_now);

    /* Hide clock until SNTP has synchronized (year >= 2020) */
    if (tm_now.tm_year + 1900 < 2020) {
        if (force || s_cached_date[0] != '\0') {
            s_cached_date[0] = '\0';
            s_cached_time[0] = '\0';
            s_cached_ampm[0] = '\0';
            lv_label_set_text(s_dim_date_lbl, "");
            lv_label_set_text(s_dim_time_lbl, "");
            lv_label_set_text(s_dim_ampm_lbl, "");
        }
        return;
    }

    static const char *const k_weekdays_long[7] = {
        "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
    };
    static const char *const k_months_long[12] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };
    static const char *const k_weekdays_short[7] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
    };
    static const char *const k_months_short[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    char date_buf[40];
    int wday = (tm_now.tm_wday >= 0 && tm_now.tm_wday < 7) ? tm_now.tm_wday : 0;
    int mon  = (tm_now.tm_mon >= 0 && tm_now.tm_mon < 12) ? tm_now.tm_mon : 0;
    if (s_is_landscape) {
        snprintf(date_buf, sizeof(date_buf), "%s, %d %s",
                 k_weekdays_long[wday], tm_now.tm_mday, k_months_long[mon]);
    } else {
        snprintf(date_buf, sizeof(date_buf), "%s, %d %s",
                 k_weekdays_short[wday], tm_now.tm_mday, k_months_short[mon]);
    }

    int h12 = tm_now.tm_hour % 12;
    if (h12 == 0) {
        h12 = 12;
    }
    char time_buf[16];
    snprintf(time_buf, sizeof(time_buf), "%d:%02d", h12, tm_now.tm_min);
    const char *ampm = (tm_now.tm_hour >= 12) ? "PM" : "AM";

    if (force || strcmp(date_buf, s_cached_date) != 0) {
        snprintf(s_cached_date, sizeof(s_cached_date), "%s", date_buf);
        lv_label_set_text(s_dim_date_lbl, s_cached_date);
    }
    if (force || strcmp(time_buf, s_cached_time) != 0) {
        snprintf(s_cached_time, sizeof(s_cached_time), "%s", time_buf);
        lv_label_set_text(s_dim_time_lbl, s_cached_time);
    }
    if (force || strcmp(ampm, s_cached_ampm) != 0) {
        snprintf(s_cached_ampm, sizeof(s_cached_ampm), "%s", ampm);
        lv_label_set_text(s_dim_ampm_lbl, s_cached_ampm);
    }
}

static void init_gradients_once(void)
{
    if (s_grads_inited) {
        return;
    }

    /* Top bar: dark at top -> transparent downward */
    s_grad_top.dir = LV_GRAD_DIR_VER;
    s_grad_top.stops_count = 2;
    s_grad_top.stops[0].color = UI_COL_BLACK;
    s_grad_top.stops[0].opa = LV_OPA_70;
    s_grad_top.stops[0].frac = 0;
    s_grad_top.stops[1].color = UI_COL_BLACK;
    s_grad_top.stops[1].opa = LV_OPA_TRANSP;
    s_grad_top.stops[1].frac = 255;

    /* Artwork top clock scrim: rich dark backing behind date/time (readable over bright landscape art) */
    s_grad_dim_top.dir = LV_GRAD_DIR_VER;
    s_grad_dim_top.stops_count = 2;
    s_grad_dim_top.stops[0].color = UI_COL_BLACK;
    s_grad_dim_top.stops[0].opa = LV_OPA_90;
    s_grad_dim_top.stops[0].frac = 128;
    s_grad_dim_top.stops[1].color = UI_COL_BLACK;
    s_grad_dim_top.stops[1].opa = LV_OPA_TRANSP;
    s_grad_dim_top.stops[1].frac = 255;

    /* Portrait bottom control scrim: transparent -> rich dark glass */
    s_grad_bottom.dir = LV_GRAD_DIR_VER;
    s_grad_bottom.stops_count = 2;
    s_grad_bottom.stops[0].color = UI_COL_BG;
    s_grad_bottom.stops[0].opa = LV_OPA_TRANSP;
    s_grad_bottom.stops[0].frac = 0;
    s_grad_bottom.stops[1].color = UI_COL_BG;
    s_grad_bottom.stops[1].opa = LV_OPA_90;
    s_grad_bottom.stops[1].frac = 96;

    /* Minimal dim overlay scrim at bottom edge */
    s_grad_dim.dir = LV_GRAD_DIR_VER;
    s_grad_dim.stops_count = 2;
    s_grad_dim.stops[0].color = UI_COL_BLACK;
    s_grad_dim.stops[0].opa = LV_OPA_TRANSP;
    s_grad_dim.stops[0].frac = 0;
    s_grad_dim.stops[1].color = UI_COL_BLACK;
    s_grad_dim.stops[1].opa = LV_OPA_80;
    s_grad_dim.stops[1].frac = 180;

    s_grads_inited = true;
}

static void apply_visibility_mode(void)
{
    bool minimal = (s_dim_mode || s_ambient_manual);

    if (s_top_bar) {
        if (minimal) lv_obj_add_flag(s_top_bar, LV_OBJ_FLAG_HIDDEN);
        else         lv_obj_remove_flag(s_top_bar, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ctrl_panel) {
        if (minimal) lv_obj_add_flag(s_ctrl_panel, LV_OBJ_FLAG_HIDDEN);
        else         lv_obj_remove_flag(s_ctrl_panel, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_dim_top_bar) {
        if (minimal) {
            lv_obj_remove_flag(s_dim_top_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_dim_top_bar);
            update_dim_clock_labels(false);
        } else {
            lv_obj_add_flag(s_dim_top_bar, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_dim_overlay) {
        if (minimal) lv_obj_remove_flag(s_dim_overlay, LV_OBJ_FLAG_HIDDEN);
        else         lv_obj_add_flag(s_dim_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    /* Pause scroll animation on the hidden title label so only one scroll anim ticks */
    if (s_title_lbl) {
        lv_label_set_long_mode(s_title_lbl, minimal ? LV_LABEL_LONG_CLIP : LV_LABEL_LONG_SCROLL_CIRCULAR);
    }
    if (s_dim_title_lbl) {
        lv_label_set_long_mode(s_dim_title_lbl, minimal ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_CLIP);
    }
}

/* =========================================================================
 * Event Handlers
 * ========================================================================= */
static void on_room_pill_click(lv_event_t *e)
{
    (void)e;
    ui_manager_open_room_modal();
}

static void on_grp_badge_click(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_set_group_vol(!s_last_group_vol);
}

static void on_art_tap(lv_event_t *e)
{
    (void)e;
    if (s_dim_mode) {
        return;
    }
    s_ambient_manual = !s_ambient_manual;
    apply_visibility_mode();
    ui_manager_set_nav_visible(!s_ambient_manual);
}

static void on_shuffle_click(lv_event_t *e)
{
    (void)e;
    const app_state_snapshot_t *snap = ui_manager_get_snapshot();
    app_controller_cmd_set_shuffle(!snap->shuffle);
}

static void on_prev_click(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_prev();
}

static void on_play_pause_click(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_play_pause();
}

static void on_next_click(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_next();
}

static void on_mute_click(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_toggle_mute();
}

static void on_vol_down_click(lv_event_t *e)
{
    (void)e;
    int step = app_config_get_vol_step();
    app_controller_cmd_step_volume(-step);
}

static void on_vol_up_click(lv_event_t *e)
{
    (void)e;
    int step = app_config_get_vol_step();
    app_controller_cmd_step_volume(step);
}

static void on_vol_slider_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *slider = lv_event_get_target(e);

    if (code == LV_EVENT_PRESSED) {
        s_vol_dragging = true;
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_vol_dragging = false;
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        int val = (int)lv_slider_get_value(slider);
        if (s_vol_lbl) {
            char buf[8];
            snprintf(buf, sizeof(buf), "%d%%", val);
            lv_label_set_text(s_vol_lbl, buf);
        }
        app_controller_cmd_set_volume(val);
    }
}

static lv_obj_t *make_round_icon_btn(lv_obj_t *parent, int size, const char *symbol,
                                     const lv_font_t *font, lv_color_t bg, lv_opa_t opa,
                                     lv_event_cb_t cb, lv_obj_t **out_lbl)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, opa, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, symbol);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, UI_COL_TEXT, 0);
    lv_obj_center(lbl);

    if (out_lbl) {
        *out_lbl = lbl;
    }
    return btn;
}

/* =========================================================================
 * Screen Creation & Destruction
 * ========================================================================= */
void ui_now_playing_create(lv_obj_t *parent, int w, int h, int nav_h)
{
    init_gradients_once();

    if (!s_ui_art_buf) {
        s_ui_art_buf = (uint16_t *)heap_caps_calloc(1, ARTWORK_BUF_BYTES,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_ui_art_buf) {
            ESP_LOGE(TAG, "Failed to allocate PSRAM UI artwork buffer");
        }
    }

    s_cached_title[0] = '\0';
    s_cached_artist[0] = '\0';
    s_cached_room[0] = '\0';
    s_cached_date[0] = '\0';
    s_cached_time[0] = '\0';
    s_cached_ampm[0] = '\0';
    s_vol_dragging = false;
    s_ambient_manual = false;

    bool landscape = (w > h);
    s_is_landscape = landscape;

    /* 1. Full-Screen Edge-to-Edge Album Artwork Background */
    s_bg_img = lv_image_create(parent);
    lv_obj_set_pos(s_bg_img, 0, 0);
    lv_obj_set_size(s_bg_img, w, h);
    lv_obj_add_flag(s_bg_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_bg_img, on_art_tap, LV_EVENT_CLICKED, NULL);

    /* 2. Top Status Scrim (Room Pill + GRP/SOLO + Wi-Fi RSSI) */
    int top_h = landscape ? 48 : 56;
    s_top_bar = lv_obj_create(parent);
    ui_style_clean_container(s_top_bar);
    lv_obj_set_pos(s_top_bar, 0, 0);
    lv_obj_set_size(s_top_bar, w, top_h);
    lv_obj_set_style_bg_opa(s_top_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(s_top_bar, &s_grad_top, 0);
    lv_obj_set_style_pad_hor(s_top_bar, 10, 0);
    lv_obj_set_style_pad_top(s_top_bar, 6, 0);
    lv_obj_set_flex_flow(s_top_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_top_bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(s_top_bar, LV_OBJ_FLAG_SCROLLABLE);

    s_room_btn = lv_button_create(s_top_bar);
    lv_obj_set_height(s_room_btn, 34);
    lv_obj_set_style_max_width(s_room_btn, landscape ? 260 : 190, 0);
    lv_obj_set_style_radius(s_room_btn, 17, 0);
    lv_obj_set_style_bg_color(s_room_btn, UI_COL_BLACK, 0);
    lv_obj_set_style_bg_opa(s_room_btn, LV_OPA_60, 0);
    lv_obj_set_style_border_color(s_room_btn, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(s_room_btn, 1, 0);
    lv_obj_set_style_pad_hor(s_room_btn, 12, 0);
    lv_obj_set_style_shadow_width(s_room_btn, 0, 0);
    lv_obj_add_event_cb(s_room_btn, on_room_pill_click, LV_EVENT_CLICKED, NULL);

    s_room_lbl = lv_label_create(s_room_btn);
    lv_label_set_text(s_room_lbl, "Sonos");
    lv_label_set_long_mode(s_room_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_room_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(s_room_lbl, UI_COL_TEXT, 0);
    lv_obj_center(s_room_lbl);

    lv_obj_t *top_right = lv_obj_create(s_top_bar);
    ui_style_clean_container(top_right);
    lv_obj_set_size(top_right, LV_SIZE_CONTENT, 34);
    lv_obj_set_flex_flow(top_right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top_right, 8, 0);

    s_grp_btn = lv_button_create(top_right);
    lv_obj_set_height(s_grp_btn, 28);
    lv_obj_set_style_radius(s_grp_btn, 14, 0);
    lv_obj_set_style_bg_color(s_grp_btn, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(s_grp_btn, LV_OPA_80, 0);
    lv_obj_set_style_pad_hor(s_grp_btn, 10, 0);
    lv_obj_set_style_shadow_width(s_grp_btn, 0, 0);
    lv_obj_add_event_cb(s_grp_btn, on_grp_badge_click, LV_EVENT_CLICKED, NULL);

    s_grp_lbl = lv_label_create(s_grp_btn);
    lv_label_set_text(s_grp_lbl, "SOLO");
    lv_obj_set_style_text_font(s_grp_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_grp_lbl, UI_COL_TEXT_DIM, 0);
    lv_obj_center(s_grp_lbl);

    s_wifi_lbl = lv_label_create(top_right);
    lv_label_set_text(s_wifi_lbl, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(s_wifi_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_wifi_lbl, UI_COL_TEXT_DIM, 0);

    /* 3. Center/Left Transparent Tap Zone (Toggle Clean Full-Screen Artwork) */
    s_tap_zone = lv_obj_create(parent);
    ui_style_clean_container(s_tap_zone);
    if (landscape) {
        lv_obj_set_pos(s_tap_zone, 0, top_h);
        lv_obj_set_size(s_tap_zone, 196, h - top_h - nav_h);
    } else {
        lv_obj_set_pos(s_tap_zone, 0, top_h);
        lv_obj_set_size(s_tap_zone, w, 128);
    }
    lv_obj_add_flag(s_tap_zone, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_tap_zone, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_tap_zone, on_art_tap, LV_EVENT_CLICKED, NULL);

    /* 4. Control Panel (Portrait Bottom Scrim OR Landscape Right Frosted Glass) */
    s_ctrl_panel = lv_obj_create(parent);
    ui_style_clean_container(s_ctrl_panel);
    lv_obj_remove_flag(s_ctrl_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_ctrl_panel, LV_FLEX_FLOW_COLUMN);

    if (landscape) {
        int panel_x = 196;
        int panel_w = w - panel_x - 8;
        int panel_h = h - top_h - nav_h - 6;
        lv_obj_set_pos(s_ctrl_panel, panel_x, top_h + 2);
        lv_obj_set_size(s_ctrl_panel, panel_w, panel_h);
        lv_obj_set_style_bg_color(s_ctrl_panel, UI_COL_BG, 0);
        lv_obj_set_style_bg_opa(s_ctrl_panel, LV_OPA_70, 0);
        lv_obj_set_style_border_color(s_ctrl_panel, UI_COL_BORDER, 0);
        lv_obj_set_style_border_width(s_ctrl_panel, 1, 0);
        lv_obj_set_style_radius(s_ctrl_panel, 16, 0);
        lv_obj_set_style_pad_hor(s_ctrl_panel, 12, 0);
        lv_obj_set_style_pad_ver(s_ctrl_panel, 10, 0);
        lv_obj_set_flex_align(s_ctrl_panel, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    } else {
        int panel_y = 184;
        int panel_h = h - nav_h - panel_y;
        lv_obj_set_pos(s_ctrl_panel, 0, panel_y);
        lv_obj_set_size(s_ctrl_panel, w, panel_h);
        lv_obj_set_style_bg_opa(s_ctrl_panel, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_grad(s_ctrl_panel, &s_grad_bottom, 0);
        lv_obj_set_style_pad_hor(s_ctrl_panel, 14, 0);
        lv_obj_set_style_pad_top(s_ctrl_panel, 10, 0);
        lv_obj_set_style_pad_bottom(s_ctrl_panel, 6, 0);
        lv_obj_set_flex_align(s_ctrl_panel, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(s_ctrl_panel, 6, 0);
    }

    /* Metadata Block */
    lv_obj_t *meta_box = lv_obj_create(s_ctrl_panel);
    ui_style_clean_container(meta_box);
    lv_obj_set_width(meta_box, LV_PCT(100));
    lv_obj_set_height(meta_box, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(meta_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(meta_box, 2, 0);
    lv_obj_remove_flag(meta_box, LV_OBJ_FLAG_SCROLLABLE);

    s_title_lbl = lv_label_create(meta_box);
    lv_obj_set_width(s_title_lbl, LV_PCT(100));
    lv_label_set_long_mode(s_title_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_duration(s_title_lbl, 12000, 0);
    lv_label_set_text(s_title_lbl, "Not Playing");
    lv_obj_set_style_text_font(s_title_lbl, lv_jp_font_26_bold(), 0);
    lv_obj_set_style_text_color(s_title_lbl, UI_COL_TEXT, 0);
    lv_obj_set_style_text_align(s_title_lbl, LV_TEXT_ALIGN_LEFT, 0);

    /* Artist capped at 2 lines (jp_20 line_h=26 -> max 52px) with ellipsis to prevent title clipping */
    s_artist_lbl = lv_label_create(meta_box);
    lv_obj_set_width(s_artist_lbl, LV_PCT(100));
    lv_obj_set_height(s_artist_lbl, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(s_artist_lbl, 52, 0);
    lv_label_set_long_mode(s_artist_lbl, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_artist_lbl, "Tap Favorites or Play on Sonos");
    lv_obj_set_style_text_font(s_artist_lbl, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(s_artist_lbl, UI_COL_TEXT_DIM, 0);
    lv_obj_set_style_text_align(s_artist_lbl, LV_TEXT_ALIGN_LEFT, 0);

    /* Transport Row */
    lv_obj_t *trans_row = lv_obj_create(s_ctrl_panel);
    ui_style_clean_container(trans_row);
    lv_obj_set_width(trans_row, LV_PCT(100));
    lv_obj_set_height(trans_row, landscape ? 56 : 64);
    lv_obj_set_flex_flow(trans_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(trans_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(trans_row, LV_OBJ_FLAG_SCROLLABLE);

    int side_sz = landscape ? 36 : 40;
    int skip_sz = landscape ? 44 : 48;
    int play_sz = landscape ? 54 : 62;

    s_shuf_btn = make_round_icon_btn(trans_row, side_sz, LV_SYMBOL_SHUFFLE,
                                     &lv_font_montserrat_16, UI_COL_SURFACE_ALT, LV_OPA_70,
                                     on_shuffle_click, &s_shuf_lbl);
    make_round_icon_btn(trans_row, skip_sz, LV_SYMBOL_PREV,
                        &lv_font_montserrat_20, UI_COL_SURFACE_ALT, LV_OPA_80,
                        on_prev_click, NULL);
    s_play_btn = make_round_icon_btn(trans_row, play_sz, LV_SYMBOL_PLAY,
                                     &lv_font_montserrat_24, UI_COL_ACCENT, LV_OPA_COVER,
                                     on_play_pause_click, &s_play_lbl);
    lv_obj_set_style_text_color(s_play_lbl, UI_COL_BG, 0);

    make_round_icon_btn(trans_row, skip_sz, LV_SYMBOL_NEXT,
                        &lv_font_montserrat_20, UI_COL_SURFACE_ALT, LV_OPA_80,
                        on_next_click, NULL);
    s_mute_btn = make_round_icon_btn(trans_row, side_sz, LV_SYMBOL_VOLUME_MAX,
                                     &lv_font_montserrat_16, UI_COL_SURFACE_ALT, LV_OPA_70,
                                     on_mute_click, &s_mute_lbl);

    /* Optimistic Volume Slider Row */
    lv_obj_t *vol_row = lv_obj_create(s_ctrl_panel);
    ui_style_clean_container(vol_row);
    lv_obj_set_width(vol_row, LV_PCT(100));
    lv_obj_set_height(vol_row, 42);
    lv_obj_set_flex_flow(vol_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(vol_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(vol_row, 8, 0);
    lv_obj_remove_flag(vol_row, LV_OBJ_FLAG_SCROLLABLE);

    make_round_icon_btn(vol_row, 34, LV_SYMBOL_MINUS,
                        &lv_font_montserrat_14, UI_COL_SURFACE_ALT, LV_OPA_80,
                        on_vol_down_click, NULL);

    s_vol_slider = lv_slider_create(vol_row);
    lv_slider_set_range(s_vol_slider, 0, 100);
    lv_obj_set_flex_grow(s_vol_slider, 1);
    lv_obj_set_height(s_vol_slider, 10);
    lv_obj_set_style_bg_color(s_vol_slider, UI_COL_SURFACE_ALT, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_vol_slider, LV_OPA_90, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_vol_slider, UI_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_vol_slider, UI_COL_WHITE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_vol_slider, 6, LV_PART_KNOB);
    lv_obj_add_event_cb(s_vol_slider, on_vol_slider_event, LV_EVENT_ALL, NULL);

    make_round_icon_btn(vol_row, 34, LV_SYMBOL_PLUS,
                        &lv_font_montserrat_14, UI_COL_SURFACE_ALT, LV_OPA_80,
                        on_vol_up_click, NULL);

    s_vol_lbl = lv_label_create(vol_row);
    lv_obj_set_width(s_vol_lbl, 40);
    lv_label_set_text(s_vol_lbl, "0%");
    lv_obj_set_style_text_font(s_vol_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_vol_lbl, UI_COL_TEXT, 0);
    lv_obj_set_style_text_align(s_vol_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    /* 5. Pure Full-Screen Artwork Overlays (DISP_DIM & Ambient Toggle ONLY) */
    /* 5a. Top Date (left, artist font/size) & 12h Time (right, artist color, title font size) */
    s_dim_top_bar = lv_obj_create(parent);
    ui_style_clean_container(s_dim_top_bar);
    lv_obj_set_size(s_dim_top_bar, w, 60);
    lv_obj_align(s_dim_top_bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_dim_top_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(s_dim_top_bar, &s_grad_dim_top, 0);
    lv_obj_set_style_pad_hor(s_dim_top_bar, 12, 0);
    lv_obj_set_style_pad_top(s_dim_top_bar, 4, 0);
    lv_obj_set_style_pad_bottom(s_dim_top_bar, 12, 0);
    lv_obj_set_flex_flow(s_dim_top_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_dim_top_bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(s_dim_top_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_dim_top_bar, LV_OBJ_FLAG_HIDDEN);

    s_dim_date_lbl = lv_label_create(s_dim_top_bar);
    lv_obj_set_flex_grow(s_dim_date_lbl, 1);
    lv_obj_set_height(s_dim_date_lbl, LV_SIZE_CONTENT);
    lv_label_set_long_mode(s_dim_date_lbl, LV_LABEL_LONG_CLIP);
    lv_label_set_text(s_dim_date_lbl, "");
    lv_obj_set_style_text_font(s_dim_date_lbl, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(s_dim_date_lbl, UI_COL_TEXT_DIM, 0);
    lv_obj_remove_flag(s_dim_date_lbl, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *time_box = lv_obj_create(s_dim_top_bar);
    ui_style_clean_container(time_box);
    lv_obj_set_size(time_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(time_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(time_box, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(time_box, 3, 0);
    lv_obj_remove_flag(time_box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_dim_time_lbl = lv_label_create(time_box);
    lv_label_set_text(s_dim_time_lbl, "");
    lv_obj_set_style_text_font(s_dim_time_lbl, lv_jp_font_26_bold(), 0);
    lv_obj_set_style_text_color(s_dim_time_lbl, UI_COL_TEXT_DIM, 0);
    lv_obj_remove_flag(s_dim_time_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_dim_ampm_lbl = lv_label_create(time_box);
    lv_label_set_text(s_dim_ampm_lbl, "");
    lv_obj_set_style_text_font(s_dim_ampm_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_dim_ampm_lbl, UI_COL_TEXT_DIM, 0);
    lv_obj_set_style_pad_bottom(s_dim_ampm_lbl, 5, 0);
    lv_obj_remove_flag(s_dim_ampm_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* 5b. Bottom Minimal Track Scrim (1-line slow scroll title + max 2-line artist) */
    int dim_h = landscape ? 116 : 126;
    s_dim_overlay = lv_obj_create(parent);
    ui_style_clean_container(s_dim_overlay);
    lv_obj_set_size(s_dim_overlay, w, dim_h);
    lv_obj_align(s_dim_overlay, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_dim_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad(s_dim_overlay, &s_grad_dim, 0);
    lv_obj_set_style_pad_hor(s_dim_overlay, 16, 0);
    lv_obj_set_style_pad_bottom(s_dim_overlay, 10, 0);
    lv_obj_set_flex_flow(s_dim_overlay, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_dim_overlay, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_dim_overlay, 2, 0);
    lv_obj_remove_flag(s_dim_overlay, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_dim_overlay, LV_OBJ_FLAG_HIDDEN);

    s_dim_title_lbl = lv_label_create(s_dim_overlay);
    lv_obj_set_width(s_dim_title_lbl, LV_PCT(100));
    lv_label_set_long_mode(s_dim_title_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_duration(s_dim_title_lbl, 12000, 0);
    lv_label_set_text(s_dim_title_lbl, "");
    lv_obj_set_style_text_font(s_dim_title_lbl, lv_jp_font_26_bold(), 0);
    lv_obj_set_style_text_color(s_dim_title_lbl, UI_COL_TEXT, 0);

    s_dim_artist_lbl = lv_label_create(s_dim_overlay);
    lv_obj_set_width(s_dim_artist_lbl, LV_PCT(100));
    lv_obj_set_height(s_dim_artist_lbl, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(s_dim_artist_lbl, 52, 0);
    lv_label_set_long_mode(s_dim_artist_lbl, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_dim_artist_lbl, "");
    lv_obj_set_style_text_font(s_dim_artist_lbl, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(s_dim_artist_lbl, UI_COL_TEXT_DIM, 0);

    update_dim_clock_labels(true);
    apply_visibility_mode();
}

void ui_now_playing_destroy(void)
{
    s_bg_img = NULL;
    s_top_bar = NULL;
    s_room_btn = NULL;
    s_room_lbl = NULL;
    s_grp_btn = NULL;
    s_grp_lbl = NULL;
    s_wifi_lbl = NULL;
    s_tap_zone = NULL;
    s_ctrl_panel = NULL;
    s_title_lbl = NULL;
    s_artist_lbl = NULL;
    s_shuf_btn = NULL;
    s_shuf_lbl = NULL;
    s_play_btn = NULL;
    s_play_lbl = NULL;
    s_mute_btn = NULL;
    s_mute_lbl = NULL;
    s_vol_slider = NULL;
    s_vol_lbl = NULL;
    s_dim_top_bar = NULL;
    s_dim_date_lbl = NULL;
    s_dim_time_lbl = NULL;
    s_dim_ampm_lbl = NULL;
    s_dim_overlay = NULL;
    s_dim_title_lbl = NULL;
    s_dim_artist_lbl = NULL;
}

void ui_now_playing_update_clock(void)
{
    if (s_dim_mode || s_ambient_manual) {
        update_dim_clock_labels(false);
    }
}

void ui_now_playing_set_dim_mode(bool dim)
{
    s_dim_mode = dim;
    if (!dim) {
        s_ambient_manual = false;
    }
    apply_visibility_mode();
}

void ui_now_playing_refresh_artwork(bool force)
{
    (void)force;
    if (!s_bg_img || !s_ui_art_buf) {
        return;
    }

    const uint16_t *src_pixels = NULL;
    int art_w = 0, art_h = 0;
    bool has_art = false;
    uint32_t ver = 0;

    if (!artwork_mgr_lock_buffer(&src_pixels, &art_w, &art_h, &has_art, &ver)) {
        return;
    }

    size_t copy_bytes = (size_t)art_w * (size_t)art_h * sizeof(uint16_t);
    if (src_pixels && art_w > 0 && art_h > 0 && copy_bytes <= ARTWORK_BUF_BYTES) {
        memcpy(s_ui_art_buf, src_pixels, copy_bytes);
        artwork_mgr_unlock_buffer();

        lv_image_cache_drop(&s_art_dsc);

        memset(&s_art_dsc, 0, sizeof(s_art_dsc));
        s_art_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_art_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_art_dsc.header.flags = 0;
        s_art_dsc.header.w = (uint32_t)art_w;
        s_art_dsc.header.h = (uint32_t)art_h;
        s_art_dsc.header.stride = (uint32_t)(art_w * 2);
        s_art_dsc.data_size = (uint32_t)copy_bytes;
        s_art_dsc.data = (const uint8_t *)s_ui_art_buf;

        lv_image_set_src(s_bg_img, &s_art_dsc);
        lv_obj_invalidate(s_bg_img);
    } else {
        artwork_mgr_unlock_buffer();
    }
}

void ui_now_playing_update(const app_state_snapshot_t *snap, bool force)
{
    if (!snap || !s_title_lbl) {
        return;
    }

    /* 1. Room Pill */
    char room_buf[80];
    if (!snap->wifi_connected) {
        snprintf(room_buf, sizeof(room_buf), "No Wi-Fi");
    } else if (snap->active_room_idx >= 0 && snap->active_room_idx < snap->room_count) {
        const sonos_room_t *r = &snap->rooms[snap->active_room_idx];
        if (r->group_member_count > 1) {
            snprintf(room_buf, sizeof(room_buf), "%s +%d", r->room_name, r->group_member_count - 1);
        } else {
            snprintf(room_buf, sizeof(room_buf), "%s", r->room_name);
        }
    } else if (snap->discovering) {
        snprintf(room_buf, sizeof(room_buf), "Scanning...");
    } else {
        snprintf(room_buf, sizeof(room_buf), "No Sonos");
    }

    if (force || strcmp(room_buf, s_cached_room) != 0) {
        snprintf(s_cached_room, sizeof(s_cached_room), "%s", room_buf);
        lv_label_set_text(s_room_lbl, room_buf);
    }

    /* 2. Group / Solo Badge */
    s_last_group_vol = snap->group_vol;
    if (s_grp_lbl && s_grp_btn) {
        lv_label_set_text(s_grp_lbl, snap->group_vol ? "GRP" : "SOLO");
        lv_obj_set_style_text_color(s_grp_lbl,
                                    snap->group_vol ? UI_COL_BG : UI_COL_TEXT_DIM, 0);
        lv_obj_set_style_bg_color(s_grp_btn,
                                  snap->group_vol ? UI_COL_ACCENT : UI_COL_SURFACE_ALT, 0);
    }

    /* 3. Wi-Fi RSSI Icon Color */
    if (s_wifi_lbl) {
        lv_color_t wc = UI_COL_TEXT_DIM;
        if (snap->wifi_connected) {
            if (snap->rssi >= -65)      wc = UI_COL_TEAL;
            else if (snap->rssi >= -78) wc = UI_COL_AMBER;
            else                        wc = UI_COL_CORAL;
        }
        lv_obj_set_style_text_color(s_wifi_lbl, wc, 0);
    }

    /* 4. Track Title & Artist/Album (only set text when changed to preserve scroll position) */
    const char *title_txt = snap->now_playing.title;
    if (title_txt[0] == '\0') {
        if (!snap->wifi_connected) {
            title_txt = "Wi-Fi Disconnected";
        } else if (snap->room_count == 0) {
            title_txt = snap->discovering ? "Finding Sonos..." : "No Sonos Found";
        } else {
            title_txt = "Ready to Play";
        }
    }

    char artist_buf[200];
    if (snap->now_playing.artist[0] != '\0' && snap->now_playing.album[0] != '\0') {
        snprintf(artist_buf, sizeof(artist_buf), "%s - %s",
                 snap->now_playing.artist, snap->now_playing.album);
    } else if (snap->now_playing.artist[0] != '\0') {
        snprintf(artist_buf, sizeof(artist_buf), "%s", snap->now_playing.artist);
    } else if (snap->now_playing.album[0] != '\0') {
        snprintf(artist_buf, sizeof(artist_buf), "%s", snap->now_playing.album);
    } else {
        snprintf(artist_buf, sizeof(artist_buf), "%s",
                 snap->wifi_connected ? "Open Favs to start music" : "Open Setup to connect Wi-Fi");
    }

    if (force || strcmp(title_txt, s_cached_title) != 0) {
        snprintf(s_cached_title, sizeof(s_cached_title), "%s", title_txt);

        /* Compute true 15 px/sec scroll duration directly in ms (0.5 px/frame @ 30 FPS
         * gives uniform 0-1-0-1 stepping cadence and avoids LVGL's 10s max_time cap). */
        lv_point_t tsz;
        lv_text_get_size(&tsz, s_cached_title, lv_jp_font_26_bold(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        uint32_t dur_ms = (uint32_t)(((uint64_t)(tsz.x + 60) * 1000ULL) / 15ULL);
        if (dur_ms < 4000U) {
            dur_ms = 4000U;
        }
        lv_obj_set_style_anim_duration(s_title_lbl, dur_ms, 0);
        lv_label_set_text(s_title_lbl, s_cached_title);
        if (s_dim_title_lbl) {
            lv_obj_set_style_anim_duration(s_dim_title_lbl, dur_ms, 0);
            lv_label_set_text(s_dim_title_lbl, s_cached_title);
        }
    }

    if (force || strcmp(artist_buf, s_cached_artist) != 0) {
        snprintf(s_cached_artist, sizeof(s_cached_artist), "%s", artist_buf);
        lv_label_set_text(s_artist_lbl, s_cached_artist);
        if (s_dim_artist_lbl) {
            lv_label_set_text(s_dim_artist_lbl, s_cached_artist);
        }
    }

    /* 5. Play/Pause, Shuffle, Mute states */
    if (s_play_lbl) {
        bool is_playing = (snap->now_playing.state == SONOS_STATE_PLAYING);
        lv_label_set_text(s_play_lbl, is_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }

    if (s_shuf_lbl && s_shuf_btn) {
        lv_obj_set_style_text_color(s_shuf_lbl,
                                    snap->shuffle ? UI_COL_ACCENT : UI_COL_TEXT_DIM, 0);
        lv_obj_set_style_border_width(s_shuf_btn, snap->shuffle ? 1 : 0, 0);
        lv_obj_set_style_border_color(s_shuf_btn, UI_COL_ACCENT, 0);
    }

    if (s_mute_lbl && s_mute_btn) {
        lv_label_set_text(s_mute_lbl, snap->now_playing.muted ? LV_SYMBOL_MUTE : LV_SYMBOL_VOLUME_MAX);
        lv_obj_set_style_text_color(s_mute_lbl,
                                    snap->now_playing.muted ? UI_COL_CORAL : UI_COL_TEXT, 0);
    }

    /* 6. Optimistic Volume Slider (do not fight active finger drag) */
    if (!s_vol_dragging && s_vol_slider && s_vol_lbl) {
        int vol = snap->display_volume;
        if (vol < 0) vol = 0;
        if (vol > 100) vol = 100;
        if (force || (int)lv_slider_get_value(s_vol_slider) != vol) {
            lv_slider_set_value(s_vol_slider, vol, LV_ANIM_OFF);
            char vbuf[8];
            snprintf(vbuf, sizeof(vbuf), "%d%%", vol);
            lv_label_set_text(s_vol_lbl, vbuf);
        }
    }
}
