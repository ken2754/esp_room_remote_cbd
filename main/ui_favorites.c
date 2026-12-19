#include "ui_internal.h"

#include <stdio.h>
#include <string.h>

#include "app_controller.h"
#include "lv_jp_font.h"

static lv_obj_t *s_list = NULL;
static lv_obj_t *s_status_lbl = NULL;
static lv_obj_t *s_spinner = NULL;

static int s_last_fav_count = -1;
static bool s_last_loading = false;
static bool s_last_loaded = false;
static bool s_last_wifi = false;
static char s_last_active_fav[96] = {0};

static void on_refresh_click(lv_event_t *e)
{
    (void)e;
    app_controller_cmd_refresh_favorites();
}

static void on_fav_row_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    app_controller_cmd_play_favorite(idx);
    ui_manager_switch_tab(UI_TAB_NOW_PLAYING);
}

void ui_favorites_create(lv_obj_t *parent, int w, int h)
{
    (void)w;
    (void)h;

    s_last_fav_count = -1;
    s_last_loading = false;
    s_last_loaded = false;
    s_last_wifi = false;
    s_last_active_fav[0] = '\0';

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(parent, 10, 0);
    lv_obj_set_style_pad_row(parent, 8, 0);

    /* Header Bar */
    lv_obj_t *hdr = lv_obj_create(parent);
    ui_style_clean_container(hdr);
    lv_obj_set_width(hdr, LV_PCT(100));
    lv_obj_set_height(hdr, 42);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(hdr);
    lv_label_set_text(title, "Sonos Favorites");
    lv_obj_set_style_text_font(title, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(title, UI_COL_TEXT, 0);

    lv_obj_t *btn_ref = lv_button_create(hdr);
    lv_obj_set_size(btn_ref, 42, 36);
    lv_obj_set_style_radius(btn_ref, 10, 0);
    lv_obj_set_style_bg_color(btn_ref, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_shadow_width(btn_ref, 0, 0);
    lv_obj_add_event_cb(btn_ref, on_refresh_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ref_lbl = lv_label_create(btn_ref);
    lv_label_set_text(ref_lbl, LV_SYMBOL_REFRESH);
    lv_obj_set_style_text_font(ref_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ref_lbl, UI_COL_ACCENT, 0);
    lv_obj_center(ref_lbl);

    /* Loading Spinner (LVGL v9 1-arg constructor) */
    s_spinner = lv_spinner_create(parent);
    lv_spinner_set_anim_params(s_spinner, 900, 200);
    lv_obj_set_size(s_spinner, 44, 44);
    lv_obj_set_style_arc_color(s_spinner, UI_COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_spinner, UI_COL_SURFACE_ALT, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_spinner, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_spinner, 5, LV_PART_MAIN);
    lv_obj_add_flag(s_spinner, LV_OBJ_FLAG_HIDDEN);

    s_status_lbl = lv_label_create(parent);
    lv_obj_set_width(s_status_lbl, LV_PCT(100));
    lv_label_set_text(s_status_lbl, "");
    lv_obj_set_style_text_font(s_status_lbl, lv_jp_font_16(), 0);
    lv_obj_set_style_text_color(s_status_lbl, UI_COL_TEXT_DIM, 0);
    lv_obj_set_style_text_align(s_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(s_status_lbl, LV_OBJ_FLAG_HIDDEN);

    /* Scrollable Favorites List */
    s_list = lv_obj_create(parent);
    ui_style_clean_container(s_list);
    lv_obj_set_width(s_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_list, 1);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 8, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
}

void ui_favorites_destroy(void)
{
    s_list = NULL;
    s_status_lbl = NULL;
    s_spinner = NULL;
}

void ui_favorites_update(const app_state_snapshot_t *snap, bool force)
{
    if (!snap || !s_list) {
        return;
    }

    bool changed = force ||
                   (snap->fav_count != s_last_fav_count) ||
                   (snap->fav_loading != s_last_loading) ||
                   (snap->fav_loaded != s_last_loaded) ||
                   (snap->wifi_connected != s_last_wifi) ||
                   (strcmp(snap->last_fav, s_last_active_fav) != 0);

    if (!changed) {
        return;
    }

    s_last_fav_count = snap->fav_count;
    s_last_loading = snap->fav_loading;
    s_last_loaded = snap->fav_loaded;
    s_last_wifi = snap->wifi_connected;
    snprintf(s_last_active_fav, sizeof(s_last_active_fav), "%s", snap->last_fav);

    if (snap->fav_loading && snap->fav_count == 0) {
        lv_obj_remove_flag(s_spinner, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_status_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_status_lbl, "Loading Sonos Favorites...");
        lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_add_flag(s_spinner, LV_OBJ_FLAG_HIDDEN);

    if (!snap->wifi_connected) {
        lv_obj_remove_flag(s_status_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_status_lbl, "Connect Wi-Fi in Setup to load Favorites");
        lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    if (snap->fav_count <= 0) {
        lv_obj_remove_flag(s_status_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_status_lbl, snap->fav_loaded
                                        ? "No Sonos Favorites found.\nTap refresh to retry."
                                        : "Tap refresh to load Sonos Favorites");
        lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_add_flag(s_status_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clean(s_list);

    for (int i = 0; i < snap->fav_count; i++) {
        const sonos_favorite_t *fav = &snap->favorites[i];
        bool is_active = (snap->last_fav[0] != '\0' && strcmp(fav->title, snap->last_fav) == 0);

        lv_obj_t *row = lv_button_create(s_list);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, 56);
        lv_obj_set_style_radius(row, 12, 0);
        lv_obj_set_style_bg_color(row, is_active ? UI_COL_ACCENT_DARK : UI_COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, is_active ? UI_COL_ACCENT : UI_COL_BORDER, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_add_event_cb(row, on_fav_row_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, fav->title);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_flex_grow(lbl, 1);
        lv_obj_set_style_text_font(lbl, lv_jp_font_20(), 0);
        lv_obj_set_style_text_color(lbl, UI_COL_TEXT, 0);

        lv_obj_t *ic = lv_label_create(row);
        lv_label_set_text(ic, is_active ? LV_SYMBOL_AUDIO : LV_SYMBOL_PLAY);
        lv_obj_set_style_text_font(ic, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(ic, is_active ? UI_COL_ACCENT : UI_COL_TEXT_DIM, 0);
    }
}
