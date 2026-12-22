#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"
#include "app_controller.h"
#include "matter_controller.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Color Palette & Typography Helpers (Dark Glass IPS Theme)
 * ========================================================================= */
#define UI_COL_BG           lv_color_hex(0x0B0F17)
#define UI_COL_SURFACE      lv_color_hex(0x161E2C)
#define UI_COL_SURFACE_ALT  lv_color_hex(0x202B3E)
#define UI_COL_BORDER       lv_color_hex(0x2E3D56)
#define UI_COL_NAV_BG       lv_color_hex(0x0D121C)
#define UI_COL_ACCENT       lv_color_hex(0x38BDF8)
#define UI_COL_ACCENT_DARK  lv_color_hex(0x0369A1)
#define UI_COL_TEXT         lv_color_hex(0xF8FAFC)
#define UI_COL_TEXT_DIM     lv_color_hex(0x94A3B8)
#define UI_COL_TEAL         lv_color_hex(0x10B981)
#define UI_COL_TEAL_DARK    lv_color_hex(0x064E3B)
#define UI_COL_AMBER        lv_color_hex(0xF59E0B)
#define UI_COL_AMBER_DARK   lv_color_hex(0x451A03)
#define UI_COL_CORAL        lv_color_hex(0xEF4444)
#define UI_COL_CORAL_DARK   lv_color_hex(0x5C1922)
#define UI_COL_BLACK        lv_color_hex(0x000000)
#define UI_COL_WHITE        lv_color_hex(0xFFFFFF)

typedef enum {
    UI_TAB_NOW_PLAYING = 0,
    UI_TAB_FAVORITES   = 1,
    UI_TAB_PLUGS       = 2,
    UI_TAB_SETTINGS    = 3,
    UI_TAB_COUNT       = 4,
} ui_tab_t;

/* =========================================================================
 * UI Manager Internal Helpers (LVGL thread unless noted)
 * ========================================================================= */
void ui_manager_switch_tab(ui_tab_t tab);
ui_tab_t ui_manager_get_active_tab(void);
const app_state_snapshot_t *ui_manager_get_snapshot(void);
void ui_manager_open_room_modal(void);
void ui_manager_close_room_modal(void);
bool ui_manager_is_room_modal_open(void);
void ui_manager_set_dim_preview(bool active, uint8_t pct);
void ui_manager_set_nav_visible(bool visible);
void ui_manager_show_toast_lvgl(const char *msg);
void ui_manager_apply_rotation_async(uint8_t rot);

static inline void ui_style_clean_container(lv_obj_t *obj)
{
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_outline_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

static inline void ui_style_card(lv_obj_t *obj)
{
    lv_obj_set_style_bg_color(obj, UI_COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, UI_COL_BORDER, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_radius(obj, 14, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_outline_width(obj, 0, 0);
}

/* =========================================================================
 * Screen 1: Now Playing (ui_now_playing.c)
 * ========================================================================= */
void ui_now_playing_create(lv_obj_t *parent, int w, int h, int nav_h);
void ui_now_playing_destroy(void);
void ui_now_playing_update(const app_state_snapshot_t *snap, bool force);
void ui_now_playing_set_dim_mode(bool dim);
void ui_now_playing_refresh_artwork(bool force);
void ui_now_playing_update_clock(void);

/* =========================================================================
 * Screen 2: Sonos Favorites (ui_favorites.c)
 * ========================================================================= */
void ui_favorites_create(lv_obj_t *parent, int w, int h);
void ui_favorites_destroy(void);
void ui_favorites_update(const app_state_snapshot_t *snap, bool force);

/* =========================================================================
 * Screen 3: Dual Smart Plug Safety Controls (ui_plugs.c)
 * ========================================================================= */
void ui_plugs_create(lv_obj_t *parent, int w, int h);
void ui_plugs_destroy(void);
void ui_plugs_update(const app_state_snapshot_t *snap, bool force);
void ui_plugs_cancel_holds(void);
bool ui_plugs_is_point_on_hold_btn(int x, int y);
void ui_plugs_on_matter_event(matter_plug_slot_t slot,
                              matter_plug_cmd_t cmd,
                              matter_plug_evt_t evt);

/* =========================================================================
 * Screen 4: Standalone On-Device Settings (ui_settings.c)
 * ========================================================================= */
void ui_settings_create(lv_obj_t *parent, int w, int h);
void ui_settings_destroy(void);
void ui_settings_update(const app_state_snapshot_t *snap, bool force);
void ui_settings_open_wifi_page(void);
int  ui_settings_get_subpage(void);
void ui_settings_set_subpage(int page);
bool ui_settings_has_modal_open(void);

#ifdef __cplusplus
}
#endif
