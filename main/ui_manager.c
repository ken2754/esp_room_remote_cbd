#include "ui_manager.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include "app_config.h"
#include "app_controller.h"
#include "artwork_mgr.h"
#include "display_drv.h"
#include "lv_jp_font.h"
#include "matter_controller.h"

static const char *TAG = "ui_mgr";

#define UI_SYNC_PERIOD_MS       100
#define UI_TOAST_DURATION_MS    2400
#define MATTER_EVT_RING_SIZE    8

typedef struct {
    matter_plug_slot_t slot;
    matter_plug_cmd_t  cmd;
    matter_plug_evt_t  evt;
} queued_matter_evt_t;

/* PSRAM-resident snapshot (via linker.lf .extram_bss) - NEVER put on stack! */
static app_state_snapshot_t s_snap;

/* Spinlock for cross-thread wake / toast / Matter events */
static portMUX_TYPE s_ui_spinlock = portMUX_INITIALIZER_UNLOCKED;

static volatile bool s_wake_pending = false;
static char s_pending_toast[64] = {0};
static bool s_has_pending_toast = false;

static queued_matter_evt_t s_matter_ring[MATTER_EVT_RING_SIZE];
static uint8_t s_matter_head = 0;
static uint8_t s_matter_tail = 0;

/* LVGL widget hierarchy (LVGL thread only) */
static lv_obj_t *s_root_scr = NULL;
static lv_obj_t *s_pages[UI_TAB_COUNT] = { NULL };
static lv_obj_t *s_nav_bar = NULL;
static lv_obj_t *s_nav_btns[UI_TAB_COUNT] = { NULL };
static lv_obj_t *s_nav_icons[UI_TAB_COUNT] = { NULL };
static lv_obj_t *s_nav_labels[UI_TAB_COUNT] = { NULL };

static lv_obj_t *s_toast_box = NULL;
static lv_obj_t *s_toast_lbl = NULL;
static int64_t   s_toast_hide_ms = 0;

static lv_obj_t *s_room_modal = NULL;
static lv_obj_t *s_room_list = NULL;
static lv_obj_t *s_room_grp_sw = NULL;

static lv_timer_t *s_sync_timer = NULL;
static lv_timer_t *s_gest_timer = NULL;

static ui_tab_t s_active_tab = UI_TAB_NOW_PLAYING;
static bool s_dim_ui_active = false;
static bool s_dim_preview_active = false;
static uint32_t s_last_state_ver = 0;
static uint32_t s_last_toast_seq = 0;
static uint32_t s_last_art_ver = 0;
static uint32_t s_tick_counter = 0;
static uint8_t s_pending_rot = 0;

static inline int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

/* =========================================================================
 * Cross-Thread Callbacks (Display Wake & Matter Plug Status)
 * ========================================================================= */
static void on_display_wake_cb(void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_ui_spinlock);
    s_wake_pending = true;
    portEXIT_CRITICAL(&s_ui_spinlock);
}

static void on_matter_status_cb(matter_plug_slot_t slot,
                                matter_plug_cmd_t cmd,
                                matter_plug_evt_t evt,
                                void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_ui_spinlock);
    uint8_t next = (uint8_t)((s_matter_head + 1U) % MATTER_EVT_RING_SIZE);
    if (next != s_matter_tail) {
        s_matter_ring[s_matter_head].slot = slot;
        s_matter_ring[s_matter_head].cmd = cmd;
        s_matter_ring[s_matter_head].evt = evt;
        s_matter_head = next;
    }
    portEXIT_CRITICAL(&s_ui_spinlock);
}

/* =========================================================================
 * Floating Toast Notification
 * ========================================================================= */
void ui_manager_show_toast(const char *msg)
{
    if (!msg || msg[0] == '\0') {
        return;
    }
    portENTER_CRITICAL(&s_ui_spinlock);
    snprintf(s_pending_toast, sizeof(s_pending_toast), "%s", msg);
    s_has_pending_toast = true;
    portEXIT_CRITICAL(&s_ui_spinlock);
}

void ui_manager_show_toast_lvgl(const char *msg)
{
    if (!msg || msg[0] == '\0' || !s_toast_box || !s_toast_lbl) {
        return;
    }
    lv_label_set_text(s_toast_lbl, msg);
    lv_obj_remove_flag(s_toast_box, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_toast_box);
    s_toast_hide_ms = now_ms() + UI_TOAST_DURATION_MS;
}

/* =========================================================================
 * Shared Sonos Room Selector Modal
 * ========================================================================= */
static void on_room_item_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    app_controller_cmd_select_room(idx);
    ui_manager_close_room_modal();
}

static void on_room_rescan_click(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_rescan_rooms();
    ui_manager_show_toast_lvgl("Scanning Sonos rooms...");
}

static void on_room_close_click(lv_event_t *e)
{
    (void)e;
    ui_manager_close_room_modal();
}

static void on_room_grp_switch(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool checked = lv_obj_has_state(sw, LV_STATE_CHECKED);
    app_controller_cmd_set_group_vol(checked);
}

static void populate_room_modal_list(void)
{
    if (!s_room_list) {
        return;
    }
    lv_obj_clean(s_room_list);

        if (s_room_grp_sw) {
        if (s_snap.group_vol) {
            lv_obj_add_state(s_room_grp_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_room_grp_sw, LV_STATE_CHECKED);
        }
    }

    if (s_snap.room_count <= 0) {
        lv_obj_t *lbl = lv_label_create(s_room_list);
        lv_label_set_text(lbl, s_snap.discovering ? "Scanning Sonos..." : "No Sonos rooms found");
        lv_obj_set_style_text_font(lbl, lv_jp_font_16(), 0);
        lv_obj_set_style_text_color(lbl, UI_COL_TEXT_DIM, 0);
        lv_obj_set_style_pad_top(lbl, 16, 0);
        return;
    }

    int w = 320, h = 480;
    display_drv_get_res(&w, &h);
    bool landscape = (w > h);

    for (int i = 0; i < s_snap.room_count; i++) {
        const sonos_room_t *r = &s_snap.rooms[i];
        bool active = (i == s_snap.active_room_idx);

        lv_obj_t *row = lv_button_create(s_room_list);
        lv_obj_set_width(row, landscape ? LV_PCT(48) : LV_PCT(100));
        lv_obj_set_height(row, 46);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, active ? UI_COL_ACCENT_DARK : UI_COL_SURFACE_ALT, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, active ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, UI_COL_ACCENT, 0);
        lv_obj_set_style_pad_hor(row, 12, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, on_room_item_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        char name_buf[96];
        if (r->group_member_count > 1) {
            snprintf(name_buf, sizeof(name_buf), "%s (+%d)", r->room_name, r->group_member_count - 1);
        } else {
            snprintf(name_buf, sizeof(name_buf), "%s", r->room_name);
        }

        lv_obj_t *name_lbl = lv_label_create(row);
        lv_label_set_text(name_lbl, name_buf);
        lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(name_lbl, 1);
        lv_obj_set_style_text_font(name_lbl, lv_jp_font_16(), 0);
        lv_obj_set_style_text_color(name_lbl, UI_COL_TEXT, 0);

        lv_obj_t *tag_lbl = lv_label_create(row);
        if (active) {
            lv_label_set_text(tag_lbl, LV_SYMBOL_OK);
            lv_obj_set_style_text_color(tag_lbl, UI_COL_ACCENT, 0);
        } else if (r->is_coordinator) {
            lv_label_set_text(tag_lbl, "COORD");
            lv_obj_set_style_text_color(tag_lbl, UI_COL_TEXT_DIM, 0);
        } else {
            lv_label_set_text(tag_lbl, "GRP");
            lv_obj_set_style_text_color(tag_lbl, UI_COL_TEXT_DIM, 0);
        }
        lv_obj_set_style_text_font(tag_lbl, &lv_font_montserrat_14, 0);
    }
}

void ui_manager_open_room_modal(void)
{
    if (!s_root_scr) {
        return;
    }
    ui_manager_close_room_modal();

    int w = 320, h = 480;
    display_drv_get_res(&w, &h);
    bool landscape = (w > h);

    s_room_modal = lv_obj_create(s_root_scr);
    ui_style_clean_container(s_room_modal);
    lv_obj_set_size(s_room_modal, w, h);
    lv_obj_set_pos(s_room_modal, 0, 0);
    lv_obj_set_style_bg_color(s_room_modal, UI_COL_BLACK, 0);
    lv_obj_set_style_bg_opa(s_room_modal, LV_OPA_70, 0);
    lv_obj_remove_flag(s_room_modal, LV_OBJ_FLAG_SCROLLABLE);

    int card_w = landscape ? (w - 32) : (w - 24);
    int card_h = landscape ? (h - 24) : 370;

    lv_obj_t *card = lv_obj_create(s_room_modal);
    ui_style_card(card);
    lv_obj_set_size(card, card_w, card_h);
    lv_obj_center(card);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 8, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    /* Header */
    lv_obj_t *hdr = lv_obj_create(card);
    ui_style_clean_container(hdr);
    lv_obj_set_width(hdr, LV_PCT(100));
    lv_obj_set_height(hdr, 38);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text(title, "Sonos Rooms");
    lv_obj_set_style_text_font(title, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(title, UI_COL_TEXT, 0);

    lv_obj_t *hdr_btns = lv_obj_create(hdr);
    ui_style_clean_container(hdr_btns);
    lv_obj_set_size(hdr_btns, LV_SIZE_CONTENT, 36);
    lv_obj_set_flex_flow(hdr_btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(hdr_btns, 6, 0);

    lv_obj_t *btn_scan = lv_button_create(hdr_btns);
    lv_obj_set_size(btn_scan, 40, 34);
    lv_obj_set_style_radius(btn_scan, 8, 0);
    lv_obj_set_style_bg_color(btn_scan, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(btn_scan, 0, 0);
    lv_obj_add_event_cb(btn_scan, on_room_rescan_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *scan_lbl = lv_label_create(btn_scan);
    lv_label_set_text(scan_lbl, LV_SYMBOL_REFRESH);
    lv_obj_set_style_text_font(scan_lbl, &lv_font_montserrat_16, 0);
    lv_obj_center(scan_lbl);

    lv_obj_t *btn_close = lv_button_create(hdr_btns);
    lv_obj_set_size(btn_close, 40, 34);
    lv_obj_set_style_radius(btn_close, 8, 0);
    lv_obj_set_style_bg_color(btn_close, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(btn_close, 0, 0);
    lv_obj_add_event_cb(btn_close, on_room_close_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *close_lbl = lv_label_create(btn_close);
    lv_label_set_text(close_lbl, LV_SYMBOL_CLOSE);
    lv_obj_set_style_text_font(close_lbl, &lv_font_montserrat_16, 0);
    lv_obj_center(close_lbl);

    /* Group Volume Switch Row */
    lv_obj_t *grp_row = lv_obj_create(card);
    ui_style_clean_container(grp_row);
    lv_obj_set_width(grp_row, LV_PCT(100));
    lv_obj_set_height(grp_row, 38);
    lv_obj_set_style_bg_color(grp_row, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(grp_row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(grp_row, 10, 0);
    lv_obj_set_style_pad_hor(grp_row, 10, 0);
    lv_obj_set_flex_flow(grp_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(grp_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *grp_lbl = lv_label_create(grp_row);
    lv_label_set_text(grp_lbl, "Group Volume");
    lv_obj_set_style_text_font(grp_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(grp_lbl, UI_COL_TEXT, 0);

    s_room_grp_sw = lv_switch_create(grp_row);
    lv_obj_set_size(s_room_grp_sw, 48, 26);
    lv_obj_set_style_bg_color(s_room_grp_sw, UI_COL_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(s_room_grp_sw, on_room_grp_switch, LV_EVENT_VALUE_CHANGED, NULL);

    /* Room List (2-column wrap in landscape, 1-column in portrait) */
    s_room_list = lv_obj_create(card);
    ui_style_clean_container(s_room_list);
    lv_obj_set_width(s_room_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_room_list, 1);
    lv_obj_set_flex_flow(s_room_list, landscape ? LV_FLEX_FLOW_ROW_WRAP : LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_room_list, 6, 0);
    if (landscape) {
        lv_obj_set_style_pad_column(s_room_list, 8, 0);
        lv_obj_set_flex_align(s_room_list, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    }
    lv_obj_set_scroll_dir(s_room_list, LV_DIR_VER);

    populate_room_modal_list();
    lv_obj_move_foreground(s_room_modal);
    if (s_toast_box) {
        lv_obj_move_foreground(s_toast_box);
    }
}

void ui_manager_close_room_modal(void)
{
    if (s_room_modal) {
        lv_obj_delete(s_room_modal);
        s_room_modal = NULL;
        s_room_list = NULL;
        s_room_grp_sw = NULL;
    }
}

bool ui_manager_is_room_modal_open(void)
{
    return (s_room_modal != NULL);
}

/* =========================================================================
 * Navigation Dock & Tab Switching
 * ========================================================================= */
static void update_nav_highlights(void)
{
    for (int i = 0; i < UI_TAB_COUNT; i++) {
        bool active = ((ui_tab_t)i == s_active_tab);
        if (s_nav_btns[i]) {
            lv_obj_set_style_bg_color(s_nav_btns[i],
                                      active ? UI_COL_SURFACE_ALT : UI_COL_NAV_BG, 0);
        }
        if (s_nav_icons[i]) {
            lv_obj_set_style_text_color(s_nav_icons[i],
                                        active ? UI_COL_ACCENT : UI_COL_TEXT_DIM, 0);
        }
        if (s_nav_labels[i]) {
            lv_obj_set_style_text_color(s_nav_labels[i],
                                        active ? UI_COL_ACCENT : UI_COL_TEXT_DIM, 0);
        }
    }
}

void ui_manager_switch_tab(ui_tab_t tab)
{
    if (tab >= UI_TAB_COUNT) {
        return;
    }

    if (s_active_tab == UI_TAB_PLUGS && tab != UI_TAB_PLUGS) {
        ui_plugs_cancel_holds();
    }

    s_active_tab = tab;

    for (int i = 0; i < UI_TAB_COUNT; i++) {
        if (!s_pages[i]) {
            continue;
        }
        if ((ui_tab_t)i == tab) {
            lv_obj_remove_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    update_nav_highlights();

    if (tab == UI_TAB_NOW_PLAYING) {
        ui_now_playing_update(&s_snap, true);
    } else if (tab == UI_TAB_FAVORITES) {
        if (!s_snap.fav_loaded && !s_snap.fav_loading && s_snap.wifi_connected) {
            app_controller_cmd_refresh_favorites();
        }
        ui_favorites_update(&s_snap, true);
    } else if (tab == UI_TAB_PLUGS) {
        ui_plugs_update(&s_snap, true);
    } else if (tab == UI_TAB_SETTINGS) {
        ui_settings_update(&s_snap, true);
    }

    if (s_nav_bar && !s_dim_ui_active) {
        lv_obj_remove_flag(s_nav_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_nav_bar);
    }
    if (s_toast_box) {
        lv_obj_move_foreground(s_toast_box);
    }
}

void ui_manager_set_nav_visible(bool visible)
{
    if (!s_nav_bar) {
        return;
    }
    if (visible && !s_dim_ui_active) {
        lv_obj_remove_flag(s_nav_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_nav_bar);
    } else {
        lv_obj_add_flag(s_nav_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

ui_tab_t ui_manager_get_active_tab(void)
{
    return s_active_tab;
}

const app_state_snapshot_t *ui_manager_get_snapshot(void)
{
    return &s_snap;
}

void ui_manager_set_dim_preview(bool active, uint8_t pct)
{
    s_dim_preview_active = active;
    display_drv_reset_idle();
    if (active) {
        display_drv_set_backlight_pct(pct, false);
    } else if (display_drv_get_power_state() == DISP_NORMAL) {
        display_drv_set_backlight_pct((uint8_t)app_config_get_active_brightness(), false);
    }
}

static void on_nav_btn_click(lv_event_t *e)
{
    ui_tab_t tab = (ui_tab_t)(intptr_t)lv_event_get_user_data(e);
    ui_manager_switch_tab(tab);
}

/* =========================================================================
 * Dim / Sleep / Wake Management
 * ========================================================================= */
static void enter_dim_ui(void)
{
    ui_plugs_cancel_holds();
    ui_manager_close_room_modal();

    if (s_active_tab != UI_TAB_NOW_PLAYING) {
        ui_manager_switch_tab(UI_TAB_NOW_PLAYING);
    }
    s_dim_ui_active = true;
    if (s_nav_bar) {
        lv_obj_add_flag(s_nav_bar, LV_OBJ_FLAG_HIDDEN);
    }
    ui_now_playing_set_dim_mode(true);
}

static void exit_dim_ui(void)
{
    if (!s_dim_ui_active) {
        return;
    }
    s_dim_ui_active = false;
    ui_now_playing_set_dim_mode(false);
    if (s_nav_bar) {
        lv_obj_remove_flag(s_nav_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_nav_bar);
    }
}

static void process_sleep_state(void)
{
    bool wake = false;
    portENTER_CRITICAL(&s_ui_spinlock);
    wake = s_wake_pending;
    s_wake_pending = false;
    portEXIT_CRITICAL(&s_ui_spinlock);

    if (wake) {
        exit_dim_ui();
        return;
    }

    if (s_dim_preview_active) {
        return;
    }

    int sleep_sec = app_config_get_sleep_sec();
    display_power_state_t pwr = display_drv_get_power_state();
    bool playing = (s_snap.now_playing.state == SONOS_STATE_PLAYING);

    if (sleep_sec <= 0) {
        if (pwr != DISP_NORMAL) {
            display_drv_set_power_state(DISP_NORMAL);
            display_drv_set_backlight_pct((uint8_t)app_config_get_active_brightness(), true);
            exit_dim_ui();
        }
        return;
    }

    if (pwr == DISP_NORMAL) {
        uint32_t idle_ms = display_drv_get_idle_ms();
        if (idle_ms >= (uint32_t)sleep_sec * 1000U) {
            if (playing) {
                enter_dim_ui();
                display_drv_set_power_state(DISP_DIM);
                display_drv_set_backlight_pct((uint8_t)app_config_get_play_brightness(), true);
            } else {
                ui_plugs_cancel_holds();
                ui_manager_close_room_modal();
                if (s_active_tab != UI_TAB_NOW_PLAYING) {
                    ui_manager_switch_tab(UI_TAB_NOW_PLAYING);
                }
                display_drv_set_power_state(DISP_OFF);
                display_drv_set_backlight_pct(0, true);
            }
        }
    } else if (pwr == DISP_DIM) {
        /* If playback stopped while dimmed, turn backlight off */
        if (!playing) {
            display_drv_set_power_state(DISP_OFF);
            display_drv_set_backlight_pct(0, true);
        }
    } else if (pwr == DISP_OFF) {
        /* If playback resumes while sleeping, transition smoothly to full-screen ambient artwork */
        if (playing) {
            enter_dim_ui();
            display_drv_set_power_state(DISP_DIM);
            display_drv_set_backlight_pct((uint8_t)app_config_get_play_brightness(), true);
        }
    }
}

/* =========================================================================
 * 100ms Periodic LVGL Sync Timer
 * ========================================================================= */
static void ui_sync_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    s_tick_counter++;

    /* 1. Drain cross-thread Matter status events */
    for (int n = 0; n < MATTER_EVT_RING_SIZE; n++) {
        queued_matter_evt_t ev;
        bool has_ev = false;
        portENTER_CRITICAL(&s_ui_spinlock);
        if (s_matter_tail != s_matter_head) {
            ev = s_matter_ring[s_matter_tail];
            s_matter_tail = (uint8_t)((s_matter_tail + 1U) % MATTER_EVT_RING_SIZE);
            has_ev = true;
        }
        portEXIT_CRITICAL(&s_ui_spinlock);

        if (!has_ev) {
            break;
        }

        ui_plugs_on_matter_event(ev.slot, ev.cmd, ev.evt);

        const char *node_name = (ev.slot == MATTER_PLUG_NODE1_MACPRO) ? "Mac Pro" : "Circulator";
        const char *cmd_name = (ev.cmd == MATTER_PLUG_CMD_ON) ? "ON" :
                               (ev.cmd == MATTER_PLUG_CMD_OFF) ? "OFF" : "TOGGLE";
        char msg[64];
        if (ev.evt == MATTER_PLUG_EVT_SUCCESS) {
            snprintf(msg, sizeof(msg), "%s: %s sent", node_name, cmd_name);
            ui_manager_show_toast_lvgl(msg);
        } else if (ev.evt == MATTER_PLUG_EVT_FAILED) {
            snprintf(msg, sizeof(msg), "%s: %s failed", node_name, cmd_name);
            ui_manager_show_toast_lvgl(msg);
        } else if (ev.evt == MATTER_PLUG_EVT_REJECTED) {
            snprintf(msg, sizeof(msg), "%s: Blocked (ON only)", node_name);
            ui_manager_show_toast_lvgl(msg);
        }
    }

    /* 2. Drain cross-thread toast notifications */
    char pending_toast[64] = {0};
    bool show_toast = false;
    portENTER_CRITICAL(&s_ui_spinlock);
    if (s_has_pending_toast) {
        snprintf(pending_toast, sizeof(pending_toast), "%s", s_pending_toast);
        s_has_pending_toast = false;
        show_toast = true;
    }
    portEXIT_CRITICAL(&s_ui_spinlock);
    if (show_toast) {
        ui_manager_show_toast_lvgl(pending_toast);
    }

    /* Auto-hide expired toast */
    if (s_toast_box && !lv_obj_has_flag(s_toast_box, LV_OBJ_FLAG_HIDDEN) &&
        now_ms() >= s_toast_hide_ms) {
        lv_obj_add_flag(s_toast_box, LV_OBJ_FLAG_HIDDEN);
    }

    /* 3. Pull snapshot from app_controller into PSRAM-backed static struct */
    app_controller_get_snapshot(&s_snap);

    bool state_changed = (s_snap.state_version != s_last_state_ver);
    if (state_changed) {
        s_last_state_ver = s_snap.state_version;
    }

    if (s_snap.toast_seq != s_last_toast_seq && s_snap.toast_msg[0] != '\0') {
        s_last_toast_seq = s_snap.toast_seq;
        ui_manager_show_toast_lvgl(s_snap.toast_msg);
    }

    /* 4. Check artwork buffer version (always keep Now Playing artwork fresh) */
    uint32_t art_ver = artwork_mgr_get_version();
    if (art_ver != s_last_art_ver) {
        s_last_art_ver = art_ver;
        ui_now_playing_refresh_artwork(false);
    }

    /* 5. Update active screen (and room modal if open) */
    if (s_room_modal && state_changed) {
        populate_room_modal_list();
    }

    if (s_active_tab == UI_TAB_NOW_PLAYING) {
        if (state_changed) {
            ui_now_playing_update(&s_snap, false);
        }
        if ((s_tick_counter % 10U) == 0U) {
            ui_now_playing_update_clock();
        }
    } else if (s_active_tab == UI_TAB_FAVORITES) {
        if (state_changed) {
            ui_favorites_update(&s_snap, false);
        }
    } else if (s_active_tab == UI_TAB_PLUGS) {
        if (state_changed || (s_tick_counter % 10U) == 0U) {
            ui_plugs_update(&s_snap, false);
        }
    } else if (s_active_tab == UI_TAB_SETTINGS) {
        /* Poll every tick for async Wi-Fi scan/connect completion + 1s telemetry refresh */
        ui_settings_update(&s_snap, state_changed || ((s_tick_counter % 10U) == 0U));
    }

    /* 6. Manage sleep / dim / wake transitions */
    process_sleep_state();
}

/* =========================================================================
 * Root UI Construction & Orientation Relayout
 * ========================================================================= */
static void build_root_layout(void)
{
    int w = 320, h = 480;
    display_drv_get_res(&w, &h);
    bool landscape = (w > h);
    int nav_h = landscape ? 46 : 54;

    lv_obj_clean(s_root_scr);
    lv_obj_set_style_bg_color(s_root_scr, UI_COL_BG, 0);
    lv_obj_set_style_bg_opa(s_root_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_root_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Create 4 screen page containers */
    for (int i = 0; i < UI_TAB_COUNT; i++) {
        s_pages[i] = lv_obj_create(s_root_scr);
        ui_style_clean_container(s_pages[i]);
        lv_obj_set_pos(s_pages[i], 0, 0);
        if (i == UI_TAB_NOW_PLAYING) {
            /* Full-screen for edge-to-edge album artwork */
            lv_obj_set_size(s_pages[i], w, h);
        } else {
            lv_obj_set_size(s_pages[i], w, h - nav_h);
        }
        lv_obj_remove_flag(s_pages[i], LV_OBJ_FLAG_SCROLLABLE);
        if ((ui_tab_t)i != s_active_tab) {
            lv_obj_add_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* Populate each screen */
    ui_now_playing_create(s_pages[UI_TAB_NOW_PLAYING], w, h, nav_h);
    ui_favorites_create(s_pages[UI_TAB_FAVORITES], w, h - nav_h);
    ui_plugs_create(s_pages[UI_TAB_PLUGS], w, h - nav_h);
    ui_settings_create(s_pages[UI_TAB_SETTINGS], w, h - nav_h);

    /* Persistent 4-tab Bottom Navigation Bar */
    s_nav_bar = lv_obj_create(s_root_scr);
    ui_style_clean_container(s_nav_bar);
    lv_obj_set_size(s_nav_bar, w, nav_h);
    lv_obj_align(s_nav_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_nav_bar, UI_COL_NAV_BG, 0);
    lv_obj_set_style_bg_opa(s_nav_bar, LV_OPA_90, 0);
    lv_obj_set_style_border_side(s_nav_bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(s_nav_bar, 1, 0);
    lv_obj_set_style_border_color(s_nav_bar, UI_COL_BORDER, 0);
    lv_obj_set_style_pad_hor(s_nav_bar, 4, 0);
    lv_obj_set_style_pad_ver(s_nav_bar, 3, 0);
    lv_obj_set_flex_flow(s_nav_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_nav_bar, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(s_nav_bar, LV_OBJ_FLAG_SCROLLABLE);

    static const char *const k_icons[UI_TAB_COUNT] = {
        LV_SYMBOL_AUDIO,
        LV_SYMBOL_LIST,
        LV_SYMBOL_POWER,
        LV_SYMBOL_SETTINGS,
    };
    static const char *const k_titles[UI_TAB_COUNT] = {
        "Playing",
        "Favs",
        "Plugs",
        "Setup",
    };

    for (int i = 0; i < UI_TAB_COUNT; i++) {
        lv_obj_t *btn = lv_button_create(s_nav_bar);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_height(btn, nav_h - 6);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 2, 0);
        lv_obj_set_flex_flow(btn, landscape ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(btn, 1, 0);
        lv_obj_set_style_pad_column(btn, 6, 0);
        lv_obj_add_event_cb(btn, on_nav_btn_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *ic = lv_label_create(btn);
        lv_label_set_text(ic, k_icons[i]);
        lv_obj_set_style_text_font(ic, &lv_font_montserrat_16, 0);

        lv_obj_t *lb = lv_label_create(btn);
        lv_label_set_text(lb, k_titles[i]);
        lv_obj_set_style_text_font(lb, &lv_font_montserrat_14, 0);

        s_nav_btns[i] = btn;
        s_nav_icons[i] = ic;
        s_nav_labels[i] = lb;
    }

    update_nav_highlights();

    /* Floating Toast Pill */
    s_toast_box = lv_obj_create(s_root_scr);
    lv_obj_set_size(s_toast_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_toast_box, w - 24, 0);
    lv_obj_align(s_toast_box, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_set_style_bg_color(s_toast_box, UI_COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_toast_box, LV_OPA_90, 0);
    lv_obj_set_style_border_color(s_toast_box, UI_COL_ACCENT, 0);
    lv_obj_set_style_border_width(s_toast_box, 1, 0);
    lv_obj_set_style_radius(s_toast_box, 18, 0);
    lv_obj_set_style_pad_hor(s_toast_box, 14, 0);
    lv_obj_set_style_pad_ver(s_toast_box, 7, 0);
    lv_obj_set_style_shadow_width(s_toast_box, 0, 0);
    lv_obj_remove_flag(s_toast_box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_toast_box, LV_OBJ_FLAG_HIDDEN);

    s_toast_lbl = lv_label_create(s_toast_box);
    lv_label_set_text(s_toast_lbl, "");
    lv_label_set_long_mode(s_toast_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_toast_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(s_toast_lbl, UI_COL_TEXT, 0);

    if (s_dim_ui_active) {
        lv_obj_add_flag(s_nav_bar, LV_OBJ_FLAG_HIDDEN);
        ui_now_playing_set_dim_mode(true);
    }

    /* Push current snapshot + artwork into freshly built widgets */
    ui_now_playing_refresh_artwork(true);
    ui_now_playing_update(&s_snap, true);
    ui_favorites_update(&s_snap, true);
    ui_plugs_update(&s_snap, true);
    ui_settings_update(&s_snap, true);
}

void ui_manager_relayout(void)
{
    if (!s_root_scr) {
        return;
    }

    ui_plugs_cancel_holds();
    ui_manager_close_room_modal();

    ui_now_playing_destroy();
    ui_favorites_destroy();
    ui_plugs_destroy();
    ui_settings_destroy();

    build_root_layout();
}

static void apply_rotation_async_cb(void *arg)
{
    (void)arg;
    uint8_t rot = s_pending_rot & 3U;
    display_drv_set_rotation(rot);
    app_config_set_rotation((int)rot);

    int w = 320, h = 480;
    display_drv_get_res(&w, &h);
    artwork_mgr_set_target_size(w, h);
    s_last_art_ver = 0;

    ui_manager_relayout();
}

void ui_manager_apply_rotation_async(uint8_t rot)
{
    s_pending_rot = rot & 3U;
    lv_async_call(apply_rotation_async_cb, NULL);
}

/* =========================================================================
 * Global Touch Gesture Controller (Y-drag Volume/Brightness, X-drag Loop Nav)
 * ========================================================================= */
#define GESTURE_LOCK_PX         22
#define GESTURE_SWIPE_X_PX      56
#define GESTURE_RING_COUNT      8  /* 0=Playing, 1=Favs, 2=Plugs, 3..7=Setup[Wi-Fi..Info] */

typedef enum {
    GEST_AXIS_NONE = 0,
    GEST_AXIS_X,
    GEST_AXIS_Y,
} gesture_axis_t;

static lv_point_t     s_gest_start = {0, 0};
static gesture_axis_t s_gest_axis = GEST_AXIS_NONE;
static bool           s_gest_was_pressed = false;
static bool           s_gest_suppressed = false;
static bool           s_gest_y_suppressed = false;
static bool           s_gest_x_fired = false;
static bool           s_gest_is_playing = false;
static int            s_gest_start_vol = 0;
static int            s_gest_start_bri = 85;
static int            s_gest_last_vol = -1;
static int            s_gest_last_bri = -1;

static int get_nav_ring_index(void)
{
    if (s_active_tab == UI_TAB_SETTINGS) {
        int sub = ui_settings_get_subpage();
        if (sub < 0) sub = 0;
        if (sub > 4) sub = 4;
        return 3 + sub;
    }
    return (int)s_active_tab;
}

static void step_nav_ring(int delta)
{
    int cur = get_nav_ring_index();
    int next = (cur + delta) % GESTURE_RING_COUNT;
    if (next < 0) {
        next += GESTURE_RING_COUNT;
    }

    ESP_LOGI(TAG, "Gesture X swipe: ring %d -> %d (delta=%d)", cur, next, delta);

    if (next < 3) {
        ui_manager_switch_tab((ui_tab_t)next);
    } else {
        int sub = next - 3;
        if (s_active_tab != UI_TAB_SETTINGS) {
            ui_manager_switch_tab(UI_TAB_SETTINGS);
        }
        ui_settings_set_subpage(sub);
    }
}

static void classify_touch_target(lv_obj_t *obj, bool *suppress_all, bool *suppress_y)
{
    lv_obj_t *cur = obj;
    for (int depth = 0; cur && depth < 8; depth++, cur = lv_obj_get_parent(cur)) {
        if (lv_obj_check_type(cur, &lv_slider_class) ||
            lv_obj_check_type(cur, &lv_switch_class) ||
            lv_obj_check_type(cur, &lv_keyboard_class)) {
            *suppress_all = true;
            return;
        }
        if (lv_obj_has_flag(cur, LV_OBJ_FLAG_SCROLLABLE) &&
            (lv_obj_get_scroll_dir(cur) & LV_DIR_VER)) {
            *suppress_y = true;
        }
    }
}

/* Note: LVGL v9 does NOT send LV_EVENT_PRESSING to lv_indev event callbacks!
 * Poll indev state/point directly on a 25 ms LVGL timer so X/Y drags work
 * reliably across every screen and widget. */
static void gesture_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    lv_indev_t *indev = display_drv_get_indev();
    if (!indev) {
        return;
    }

    bool pressed = (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED);
    lv_point_t pt = {0, 0};
    lv_indev_get_point(indev, &pt);

    if (pressed && !s_gest_was_pressed) {
        /* Touch-down edge */
        s_gest_was_pressed = true;
        s_gest_start = pt;
        s_gest_axis = GEST_AXIS_NONE;
        s_gest_suppressed = false;
        s_gest_y_suppressed = false;
        s_gest_x_fired = false;
        s_gest_last_vol = -1;
        s_gest_last_bri = -1;

        if (display_drv_get_power_state() != DISP_NORMAL ||
            ui_manager_is_room_modal_open() ||
            ui_settings_has_modal_open()) {
            s_gest_suppressed = true;
            return;
        }

        /* Disable Y-drag gesture on scrollable list screens so vertical scrolling never conflicts */
        if (s_active_tab == UI_TAB_FAVORITES ||
            (s_active_tab == UI_TAB_SETTINGS && ui_settings_get_subpage() == 0 /* SET_PAGE_WIFI */)) {
            s_gest_y_suppressed = true;
        }

        lv_obj_t *act = lv_indev_get_active_obj();
        classify_touch_target(act, &s_gest_suppressed, &s_gest_y_suppressed);
        if (s_gest_suppressed) {
            return;
        }

        s_gest_is_playing = (s_snap.now_playing.state == SONOS_STATE_PLAYING);
        s_gest_start_vol = s_snap.display_volume;
        s_gest_start_bri = app_config_get_active_brightness();
    } else if (pressed && s_gest_was_pressed) {
        /* Dragging */
        if (s_gest_suppressed || s_gest_x_fired) {
            return;
        }

        int dx = pt.x - s_gest_start.x;
        int dy = pt.y - s_gest_start.y;
        int adx = abs(dx);
        int ady = abs(dy);

        if (s_gest_axis == GEST_AXIS_NONE) {
            if (adx >= GESTURE_LOCK_PX && adx * 10 > ady * 13) {
                s_gest_axis = GEST_AXIS_X;
                if (s_active_tab == UI_TAB_PLUGS) {
                    ui_plugs_cancel_holds();
                }
            } else if (!s_gest_y_suppressed && ady >= GESTURE_LOCK_PX && ady * 10 > adx * 13) {
                s_gest_axis = GEST_AXIS_Y;
                if (s_active_tab == UI_TAB_PLUGS) {
                    ui_plugs_cancel_holds();
                }
                lv_obj_t *act = lv_indev_get_active_obj();
                if (act) {
                    lv_obj_remove_state(act, LV_STATE_PRESSED);
                }
            } else {
                return;
            }
        }

        if (s_gest_axis == GEST_AXIS_X) {
            if (adx >= GESTURE_SWIPE_X_PX) {
                s_gest_x_fired = true;
                if (s_active_tab == UI_TAB_PLUGS) {
                    ui_plugs_cancel_holds();
                }
                lv_obj_t *act = lv_indev_get_active_obj();
                if (act) {
                    lv_obj_remove_state(act, LV_STATE_PRESSED);
                }
                lv_indev_wait_release(indev);
                step_nav_ring(dx < 0 ? 1 : -1);
            }
        } else if (s_gest_axis == GEST_AXIS_Y) {
            int disp_w = 320, disp_h = 480;
            display_drv_get_res(&disp_w, &disp_h);
            if (disp_h < 100) disp_h = 320;
            char hud[32];
            if (s_gest_is_playing) {
                /* Limit max volume delta to +/-20% across full screen height in both orientations */
                int delta_vol = ((-dy) * 20) / disp_h;
                int vol = s_gest_start_vol + delta_vol;
                if (vol < 0) vol = 0;
                if (vol > 100) vol = 100;
                if (vol != s_gest_last_vol) {
                    s_gest_last_vol = vol;
                    app_controller_cmd_set_volume(vol);
                    snprintf(hud, sizeof(hud), LV_SYMBOL_VOLUME_MAX " Vol: %d%%", vol);
                    ui_manager_show_toast_lvgl(hud);
                }
            } else {
                int delta_bri = (-dy) / 2;
                int bri = s_gest_start_bri + delta_bri;
                if (bri < 10) bri = 10;
                if (bri > 100) bri = 100;
                if (bri != s_gest_last_bri) {
                    s_gest_last_bri = bri;
                    display_drv_set_backlight_pct((uint8_t)bri, false);
                    snprintf(hud, sizeof(hud), LV_SYMBOL_EYE_OPEN " Bri: %d%%", bri);
                    ui_manager_show_toast_lvgl(hud);
                }
            }
        }
    } else if (!pressed && s_gest_was_pressed) {
        /* Touch-up edge */
        if (s_gest_axis == GEST_AXIS_Y && !s_gest_is_playing && s_gest_last_bri >= 10) {
            app_config_set_active_brightness(s_gest_last_bri);
        }
        s_gest_was_pressed = false;
        s_gest_axis = GEST_AXIS_NONE;
        s_gest_suppressed = false;
        s_gest_y_suppressed = false;
        s_gest_x_fired = false;
        s_gest_last_vol = -1;
        s_gest_last_bri = -1;
    }
}

esp_err_t ui_manager_init(void)
{
    display_drv_set_wake_cb(on_display_wake_cb, NULL);
    matter_controller_register_status_cb(on_matter_status_cb, NULL);

    app_controller_get_snapshot(&s_snap);
    s_last_state_ver = s_snap.state_version;
    s_last_toast_seq = s_snap.toast_seq;

    if (!lvgl_port_lock(0)) {
        ESP_LOGE(TAG, "Failed to lock LVGL port during ui_manager_init");
        return ESP_FAIL;
    }

    s_root_scr = lv_screen_active();
    build_root_layout();

    s_gest_timer = lv_timer_create(gesture_timer_cb, 25, NULL);

    /* First-boot convenience: if no Wi-Fi credentials exist, jump straight to Wi-Fi Setup */
    if (!app_config_has_wifi_creds()) {
        ui_manager_switch_tab(UI_TAB_SETTINGS);
        ui_settings_open_wifi_page();
    }

    s_sync_timer = lv_timer_create(ui_sync_timer_cb, UI_SYNC_PERIOD_MS, NULL);
    lvgl_port_unlock();

    ESP_LOGI(TAG, "UI manager initialized");
    return ESP_OK;
}
