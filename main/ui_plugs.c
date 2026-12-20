#include "ui_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "app_controller.h"
#include "lv_jp_font.h"
#include "matter_controller.h"

static const char *TAG = "ui_plugs";

/* =========================================================================
 * Strict Hold-to-Trigger Constants (Anti-Accidental Activation)
 * ========================================================================= */
#define PLUG_HOLD_THRESHOLD_MS  1000
#define PLUG_COOLDOWN_MS        1500
#define PLUG_ANIM_TICK_MS       20

typedef enum {
    HOLD_STATE_IDLE = 0,
    HOLD_STATE_HOLDING,
    HOLD_STATE_FIRED_COOLDOWN,
} hold_state_t;

typedef enum {
    PLUG_BTN_NODE1_ON  = 0,  /* Node 1 (Mac Pro): STRICTLY ONE-WAY OFF->ON ONLY */
    PLUG_BTN_NODE2_ON  = 1,  /* Node 2 (Circulator): ON */
    PLUG_BTN_NODE2_OFF = 2,  /* Node 2 (Circulator): OFF */
    PLUG_BTN_COUNT     = 3,
} plug_btn_id_t;

typedef struct {
    plug_btn_id_t      id;
    matter_plug_slot_t slot;
    matter_plug_cmd_t  cmd;
    const char        *idle_text;
    const char        *fired_text;
    lv_color_t         idle_bg;
    lv_color_t         fill_col;
    lv_obj_t          *btn;
    lv_obj_t          *bar;
    lv_obj_t          *lbl;
    lv_timer_t        *timer;
    hold_state_t       state;
    int64_t            press_start_ms;
    int64_t            cooldown_until_ms;
    bool               finger_down;
    bool               enabled;
} hold_btn_t;

static hold_btn_t s_btns[PLUG_BTN_COUNT];

static lv_obj_t *s_scroll_cont = NULL;
static lv_obj_t *s_n1_status_lbl = NULL;
static lv_obj_t *s_n2_status_lbl = NULL;
static lv_obj_t *s_n2_ac_badge = NULL;
static lv_obj_t *s_n2_ac_lbl = NULL;

static char s_n1_feedback[64] = {0};
static char s_n2_feedback[64] = {0};

static inline int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static void sync_parent_scroll_lock(void)
{
    /* Screen fits without scrolling in both orientations; keep container non-scrollable. */
    if (s_scroll_cont) {
        lv_obj_remove_flag(s_scroll_cont, LV_OBJ_FLAG_SCROLLABLE);
    }
}

static void reset_btn_to_idle(hold_btn_t *b)
{
    if (b->timer) {
        lv_timer_delete(b->timer);
        b->timer = NULL;
    }
    b->state = HOLD_STATE_IDLE;
    b->press_start_ms = 0;
    b->cooldown_until_ms = 0;

    if (b->bar) {
        lv_bar_set_value(b->bar, 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(b->bar, b->fill_col, LV_PART_INDICATOR);
    }
    if (b->lbl) {
        lv_label_set_text(b->lbl, b->enabled ? b->idle_text : "Not Paired");
        lv_obj_set_style_text_color(b->lbl, b->enabled ? UI_COL_TEXT : UI_COL_TEXT_DIM, 0);
    }
    sync_parent_scroll_lock();
}

static void hold_timer_cb(lv_timer_t *t)
{
    hold_btn_t *b = (hold_btn_t *)lv_timer_get_user_data(t);
    if (!b || !b->btn) {
        return;
    }

    int64_t t_now = now_ms();

    if (b->state == HOLD_STATE_HOLDING) {
        if (!b->finger_down || !b->enabled) {
            reset_btn_to_idle(b);
            return;
        }

        int64_t elapsed = t_now - b->press_start_ms;
        if (elapsed >= PLUG_HOLD_THRESHOLD_MS) {
            /* =============================================================
             * CONTINUOUS HOLD >= 1000 ms REACHED -> FIRE ONCE & COOLDOWN
             * ============================================================= */
            b->state = HOLD_STATE_FIRED_COOLDOWN;
            b->cooldown_until_ms = t_now + PLUG_COOLDOWN_MS;
            sync_parent_scroll_lock();

            if (b->bar) {
                lv_bar_set_value(b->bar, 100, LV_ANIM_OFF);
            }
            if (b->lbl) {
                lv_label_set_text(b->lbl, b->fired_text);
                lv_obj_set_style_text_color(b->lbl, UI_COL_WHITE, 0);
            }

            /* Layer-1 Safety Invariant: Node 1 (Mac Pro) can ONLY ever send ON */
            matter_plug_cmd_t safe_cmd = b->cmd;
            if (b->slot == MATTER_PLUG_NODE1_MACPRO) {
                safe_cmd = MATTER_PLUG_CMD_ON;
            }

            ESP_LOGI(TAG, "Hold >=1000ms confirmed: slot=%d cmd=%d", (int)b->slot, (int)safe_cmd);
            esp_err_t err = app_controller_cmd_plug(b->slot, safe_cmd);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "app_controller_cmd_plug failed: %s", esp_err_to_name(err));
                if (b->slot == MATTER_PLUG_NODE1_MACPRO) {
                    snprintf(s_n1_feedback, sizeof(s_n1_feedback), "Send failed (%s)", esp_err_to_name(err));
                    if (s_n1_status_lbl) lv_label_set_text(s_n1_status_lbl, s_n1_feedback);
                } else {
                    snprintf(s_n2_feedback, sizeof(s_n2_feedback), "Send failed (%s)", esp_err_to_name(err));
                    if (s_n2_status_lbl) lv_label_set_text(s_n2_status_lbl, s_n2_feedback);
                }
            }
        } else {
            int pct = (int)((elapsed * 100LL) / PLUG_HOLD_THRESHOLD_MS);
            if (pct < 0) pct = 0;
            if (pct > 99) pct = 99;
            if (b->bar) {
                lv_bar_set_value(b->bar, pct, LV_ANIM_OFF);
            }
            if (b->lbl) {
                int tenths = (int)((PLUG_HOLD_THRESHOLD_MS - elapsed + 99LL) / 100LL);
                if (tenths < 1) tenths = 1;
                char buf[32];
                snprintf(buf, sizeof(buf), "Hold... %d.%ds", tenths / 10, tenths % 10);
                lv_label_set_text(b->lbl, buf);
            }
        }
    } else if (b->state == HOLD_STATE_FIRED_COOLDOWN) {
        /* Stay in cooldown until BOTH finger released AND 1500ms elapsed */
        if (!b->finger_down && t_now >= b->cooldown_until_ms) {
            reset_btn_to_idle(b);
        }
    }
}

static void on_hold_btn_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    hold_btn_t *b = (hold_btn_t *)lv_event_get_user_data(e);
    if (!b) {
        return;
    }

    if (code == LV_EVENT_PRESSED) {
        if (!b->enabled || b->state != HOLD_STATE_IDLE) {
            return;
        }
        b->finger_down = true;
        b->state = HOLD_STATE_HOLDING;
        b->press_start_ms = now_ms();
        sync_parent_scroll_lock();

        if (b->bar) {
            lv_bar_set_value(b->bar, 2, LV_ANIM_OFF);
        }
        if (b->lbl) {
            lv_label_set_text(b->lbl, "Hold... 1.0s");
        }
        if (!b->timer) {
            b->timer = lv_timer_create(hold_timer_cb, PLUG_ANIM_TICK_MS, b);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST || code == LV_EVENT_DEFOCUSED) {
        b->finger_down = false;
        if (b->state == HOLD_STATE_HOLDING) {
            /* Released before 1000ms -> IGNORE SILENTLY, ZERO commands sent! */
            reset_btn_to_idle(b);
        } else if (b->state == HOLD_STATE_FIRED_COOLDOWN && now_ms() >= b->cooldown_until_ms) {
            reset_btn_to_idle(b);
        }
    }
}

static void create_hold_button(lv_obj_t *parent, hold_btn_t *b, int h)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_height(btn, h);
    lv_obj_set_style_bg_color(btn, b->idle_bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, b->fill_col, 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_clip_corner(btn, true, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);

    /* Critical: Clear SCROLL_CHAIN so finger micro-jitter never cancels a 1s hold */
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(btn, on_hold_btn_event, LV_EVENT_ALL, b);

    /* Full-button animated hold progress bar (0..100% over 1000ms) */
    lv_obj_t *bar = lv_bar_create(btn);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);
    lv_obj_set_size(bar, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, b->fill_col, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_80, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 0, LV_PART_INDICATOR);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, b->idle_text);
    lv_obj_set_style_text_font(lbl, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(lbl, UI_COL_TEXT, 0);
    lv_obj_center(lbl);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

    b->btn = btn;
    b->bar = bar;
    b->lbl = lbl;
    b->state = HOLD_STATE_IDLE;
    b->finger_down = false;
    b->timer = NULL;
}

static void refresh_plug_config_state(void)
{
    matter_plug_target_t t1 = {0}, t2 = {0};
    matter_controller_get_plug_target(MATTER_PLUG_NODE1_MACPRO, &t1);
    matter_controller_get_plug_target(MATTER_PLUG_NODE2_CIRCULATOR, &t2);

    /* Node 1 (Mac Pro - 1-Way ON Only) */
    s_btns[PLUG_BTN_NODE1_ON].enabled = t1.valid;
    if (s_btns[PLUG_BTN_NODE1_ON].btn) {
        lv_obj_set_style_opa(s_btns[PLUG_BTN_NODE1_ON].btn,
                             t1.valid ? LV_OPA_COVER : LV_OPA_40, 0);
        if (s_btns[PLUG_BTN_NODE1_ON].state == HOLD_STATE_IDLE && s_btns[PLUG_BTN_NODE1_ON].lbl) {
            lv_label_set_text(s_btns[PLUG_BTN_NODE1_ON].lbl,
                              t1.valid ? s_btns[PLUG_BTN_NODE1_ON].idle_text : "Not Paired");
        }
    }
    if (s_n1_status_lbl) {
        if (s_n1_feedback[0] != '\0') {
            lv_label_set_text(s_n1_status_lbl, s_n1_feedback);
        } else if (t1.valid) {
            char buf[48];
            snprintf(buf, sizeof(buf), "0x%" PRIX64 " EP%u  Ready",
                     t1.node_id, (unsigned)t1.endpoint_id);
            lv_label_set_text(s_n1_status_lbl, buf);
        } else {
            lv_label_set_text(s_n1_status_lbl, "Unpaired");
        }
    }

    /* Node 2 (Circulator - Bidirectional ON / OFF) */
    s_btns[PLUG_BTN_NODE2_ON].enabled = t2.valid;
    s_btns[PLUG_BTN_NODE2_OFF].enabled = t2.valid;
    for (int i = PLUG_BTN_NODE2_ON; i <= PLUG_BTN_NODE2_OFF; i++) {
        if (s_btns[i].btn) {
            lv_obj_set_style_opa(s_btns[i].btn, t2.valid ? LV_OPA_COVER : LV_OPA_40, 0);
            if (s_btns[i].state == HOLD_STATE_IDLE && s_btns[i].lbl) {
                lv_label_set_text(s_btns[i].lbl,
                                  t2.valid ? s_btns[i].idle_text : "Not Paired");
            }
        }
    }
    if (s_n2_status_lbl) {
        if (s_n2_feedback[0] != '\0') {
            lv_label_set_text(s_n2_status_lbl, s_n2_feedback);
        } else if (t2.valid) {
            char buf[48];
            snprintf(buf, sizeof(buf), "0x%" PRIX64 " EP%u  Ready",
                     t2.node_id, (unsigned)t2.endpoint_id);
            lv_label_set_text(s_n2_status_lbl, buf);
        } else {
            lv_label_set_text(s_n2_status_lbl, "Unpaired");
        }
    }

    /* ECHONET Lite AC Link Badge on Node 2 */
    if (s_n2_ac_badge && s_n2_ac_lbl) {
        char ac_ip[APP_CONFIG_AC_IP_MAX_LEN] = {0};
        bool has_ac = (app_config_get_ac_ip(ac_ip, sizeof(ac_ip)) == ESP_OK && ac_ip[0] != '\0');
        if (has_ac) {
            int ac_st = matter_controller_get_ac_power_state();
            if (ac_st == 1) {
                lv_label_set_text(s_n2_ac_lbl, "AC: ON");
                lv_obj_set_style_bg_color(s_n2_ac_badge, UI_COL_TEAL_DARK, 0);
                lv_obj_set_style_text_color(s_n2_ac_lbl, UI_COL_TEAL, 0);
            } else if (ac_st == 0) {
                lv_label_set_text(s_n2_ac_lbl, "AC: OFF");
                lv_obj_set_style_bg_color(s_n2_ac_badge, UI_COL_SURFACE_ALT, 0);
                lv_obj_set_style_text_color(s_n2_ac_lbl, UI_COL_TEXT_DIM, 0);
            } else {
                lv_label_set_text(s_n2_ac_lbl, "AC Link");
                lv_obj_set_style_bg_color(s_n2_ac_badge, UI_COL_SURFACE_ALT, 0);
                lv_obj_set_style_text_color(s_n2_ac_lbl, UI_COL_ACCENT, 0);
            }
            lv_obj_remove_flag(s_n2_ac_badge, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_n2_ac_badge, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ui_plugs_create(lv_obj_t *parent, int w, int h)
{
    bool landscape = (w > h);
    (void)h;

    memset(s_btns, 0, sizeof(s_btns));

    /* Node 1 (Mac Pro): STRICTLY ONE-WAY OFF->ON ONLY! */
    s_btns[PLUG_BTN_NODE1_ON].id = PLUG_BTN_NODE1_ON;
    s_btns[PLUG_BTN_NODE1_ON].slot = MATTER_PLUG_NODE1_MACPRO;
    s_btns[PLUG_BTN_NODE1_ON].cmd = MATTER_PLUG_CMD_ON;
    s_btns[PLUG_BTN_NODE1_ON].idle_text = "ON";
    s_btns[PLUG_BTN_NODE1_ON].fired_text = LV_SYMBOL_OK " ON Sent";
    s_btns[PLUG_BTN_NODE1_ON].idle_bg = UI_COL_TEAL_DARK;
    s_btns[PLUG_BTN_NODE1_ON].fill_col = UI_COL_TEAL;

    /* Node 2 (Circulator): Explicit ON & OFF (each requires >=1000ms hold) */
    s_btns[PLUG_BTN_NODE2_ON].id = PLUG_BTN_NODE2_ON;
    s_btns[PLUG_BTN_NODE2_ON].slot = MATTER_PLUG_NODE2_CIRCULATOR;
    s_btns[PLUG_BTN_NODE2_ON].cmd = MATTER_PLUG_CMD_ON;
    s_btns[PLUG_BTN_NODE2_ON].idle_text = "ON";
    s_btns[PLUG_BTN_NODE2_ON].fired_text = LV_SYMBOL_OK " ON Sent";
    s_btns[PLUG_BTN_NODE2_ON].idle_bg = UI_COL_TEAL_DARK;
    s_btns[PLUG_BTN_NODE2_ON].fill_col = UI_COL_TEAL;

    s_btns[PLUG_BTN_NODE2_OFF].id = PLUG_BTN_NODE2_OFF;
    s_btns[PLUG_BTN_NODE2_OFF].slot = MATTER_PLUG_NODE2_CIRCULATOR;
    s_btns[PLUG_BTN_NODE2_OFF].cmd = MATTER_PLUG_CMD_OFF;
    s_btns[PLUG_BTN_NODE2_OFF].idle_text = "OFF";
    s_btns[PLUG_BTN_NODE2_OFF].fired_text = LV_SYMBOL_OK " OFF Sent";
    s_btns[PLUG_BTN_NODE2_OFF].idle_bg = UI_COL_CORAL_DARK;
    s_btns[PLUG_BTN_NODE2_OFF].fill_col = UI_COL_CORAL;

    s_scroll_cont = lv_obj_create(parent);
    ui_style_clean_container(s_scroll_cont);
    lv_obj_set_size(s_scroll_cont, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_all(s_scroll_cont, 12, 0);
    lv_obj_remove_flag(s_scroll_cont, LV_OBJ_FLAG_SCROLLABLE);

    if (landscape) {
        /* 2-column side-by-side layout in landscape (zero scrolling!) */
        lv_obj_set_flex_flow(s_scroll_cont, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(s_scroll_cont, 16, 0);
    } else {
        /* 2-row stacked layout in portrait (zero scrolling!) */
        lv_obj_set_flex_flow(s_scroll_cont, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(s_scroll_cont, 20, 0);
    }

    /* =====================================================================
     * CARD 1 — Node 1: Mac Pro Power (ONE-WAY OFF->ON ONLY)
     * ===================================================================== */
    lv_obj_t *card1 = lv_obj_create(s_scroll_cont);
    ui_style_card(card1);
    if (landscape) {
        lv_obj_set_height(card1, LV_PCT(100));
        lv_obj_set_flex_grow(card1, 1);
    } else {
        lv_obj_set_width(card1, LV_PCT(100));
        lv_obj_set_flex_grow(card1, 1);
    }
    lv_obj_set_style_pad_all(card1, 14, 0);
    lv_obj_set_flex_flow(card1, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card1, 10, 0);
    lv_obj_remove_flag(card1, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *c1_hdr = lv_obj_create(card1);
    ui_style_clean_container(c1_hdr);
    lv_obj_set_width(c1_hdr, LV_PCT(100));
    lv_obj_set_height(c1_hdr, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c1_hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c1_hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *c1_title = lv_label_create(c1_hdr);
    lv_label_set_text(c1_title, LV_SYMBOL_POWER " Mac Pro");
    lv_obj_set_style_text_font(c1_title, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(c1_title, UI_COL_TEXT, 0);

    lv_obj_t *badge1 = lv_obj_create(c1_hdr);
    ui_style_clean_container(badge1);
    lv_obj_set_size(badge1, LV_SIZE_CONTENT, 24);
    lv_obj_set_style_bg_color(badge1, UI_COL_AMBER_DARK, 0);
    lv_obj_set_style_bg_opa(badge1, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(badge1, UI_COL_AMBER, 0);
    lv_obj_set_style_border_width(badge1, 1, 0);
    lv_obj_set_style_radius(badge1, 12, 0);
    lv_obj_set_style_pad_hor(badge1, 8, 0);

    lv_obj_t *badge1_lbl = lv_label_create(badge1);
    lv_label_set_text(badge1_lbl, "ON ONLY");
    lv_obj_set_style_text_font(badge1_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(badge1_lbl, UI_COL_AMBER, 0);
    lv_obj_center(badge1_lbl);

    /* Single ON-only Hold Button (NO OFF / NO TOGGLE anywhere!) */
    create_hold_button(card1, &s_btns[PLUG_BTN_NODE1_ON], landscape ? 88 : 96);
    lv_obj_set_width(s_btns[PLUG_BTN_NODE1_ON].btn, LV_PCT(100));
    lv_obj_set_flex_grow(s_btns[PLUG_BTN_NODE1_ON].btn, 1);

    s_n1_status_lbl = lv_label_create(card1);
    lv_obj_set_width(s_n1_status_lbl, LV_PCT(100));
    lv_label_set_text(s_n1_status_lbl, "");
    lv_obj_set_style_text_font(s_n1_status_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_n1_status_lbl, UI_COL_TEXT_DIM, 0);

    /* =====================================================================
     * CARD 2 — Node 2: Circulator (Bidirectional ON / OFF + AC Link)
     * ===================================================================== */
    lv_obj_t *card2 = lv_obj_create(s_scroll_cont);
    ui_style_card(card2);
    if (landscape) {
        lv_obj_set_height(card2, LV_PCT(100));
        lv_obj_set_flex_grow(card2, 1);
    } else {
        lv_obj_set_width(card2, LV_PCT(100));
        lv_obj_set_flex_grow(card2, 1);
    }
    lv_obj_set_style_pad_all(card2, 14, 0);
    lv_obj_set_flex_flow(card2, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card2, 10, 0);
    lv_obj_remove_flag(card2, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *c2_hdr = lv_obj_create(card2);
    ui_style_clean_container(c2_hdr);
    lv_obj_set_width(c2_hdr, LV_PCT(100));
    lv_obj_set_height(c2_hdr, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c2_hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c2_hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *c2_title = lv_label_create(c2_hdr);
    lv_label_set_text(c2_title, LV_SYMBOL_REFRESH " Circulator");
    lv_obj_set_style_text_font(c2_title, lv_jp_font_20(), 0);
    lv_obj_set_style_text_color(c2_title, UI_COL_TEXT, 0);

    s_n2_ac_badge = lv_obj_create(c2_hdr);
    ui_style_clean_container(s_n2_ac_badge);
    lv_obj_set_size(s_n2_ac_badge, LV_SIZE_CONTENT, 24);
    lv_obj_set_style_bg_color(s_n2_ac_badge, UI_COL_SURFACE_ALT, 0);
    lv_obj_set_style_bg_opa(s_n2_ac_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_n2_ac_badge, 12, 0);
    lv_obj_set_style_pad_hor(s_n2_ac_badge, 8, 0);

    s_n2_ac_lbl = lv_label_create(s_n2_ac_badge);
    lv_label_set_text(s_n2_ac_lbl, "AC Link");
    lv_obj_set_style_text_font(s_n2_ac_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_n2_ac_lbl, UI_COL_ACCENT, 0);
    lv_obj_center(s_n2_ac_lbl);

    /* Two explicit Hold buttons (stacked in narrow landscape column, side-by-side in portrait) */
    lv_obj_t *c2_row = lv_obj_create(card2);
    ui_style_clean_container(c2_row);
    lv_obj_set_width(c2_row, LV_PCT(100));
    lv_obj_set_flex_grow(c2_row, 1);
    if (landscape) {
        lv_obj_set_flex_flow(c2_row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(c2_row, 12, 0);
    } else {
        lv_obj_set_flex_flow(c2_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(c2_row, 16, 0);
    }
    lv_obj_remove_flag(c2_row, LV_OBJ_FLAG_SCROLLABLE);

    create_hold_button(c2_row, &s_btns[PLUG_BTN_NODE2_ON], 56);
    lv_obj_set_flex_grow(s_btns[PLUG_BTN_NODE2_ON].btn, 1);
    if (landscape) {
        lv_obj_set_width(s_btns[PLUG_BTN_NODE2_ON].btn, LV_PCT(100));
    } else {
        lv_obj_set_height(s_btns[PLUG_BTN_NODE2_ON].btn, LV_PCT(100));
    }

    create_hold_button(c2_row, &s_btns[PLUG_BTN_NODE2_OFF], 56);
    lv_obj_set_flex_grow(s_btns[PLUG_BTN_NODE2_OFF].btn, 1);
    if (landscape) {
        lv_obj_set_width(s_btns[PLUG_BTN_NODE2_OFF].btn, LV_PCT(100));
    } else {
        lv_obj_set_height(s_btns[PLUG_BTN_NODE2_OFF].btn, LV_PCT(100));
    }

    s_n2_status_lbl = lv_label_create(card2);
    lv_obj_set_width(s_n2_status_lbl, LV_PCT(100));
    lv_label_set_text(s_n2_status_lbl, "");
    lv_obj_set_style_text_font(s_n2_status_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_n2_status_lbl, UI_COL_TEXT_DIM, 0);

    refresh_plug_config_state();
}

void ui_plugs_cancel_holds(void)
{
    for (int i = 0; i < PLUG_BTN_COUNT; i++) {
        s_btns[i].finger_down = false;
        if (s_btns[i].state == HOLD_STATE_HOLDING) {
            reset_btn_to_idle(&s_btns[i]);
        }
    }
    sync_parent_scroll_lock();
}

bool ui_plugs_is_point_on_hold_btn(int x, int y)
{
    for (int i = 0; i < PLUG_BTN_COUNT; i++) {
        if (!s_btns[i].btn) {
            continue;
        }
        lv_area_t a;
        lv_obj_get_coords(s_btns[i].btn, &a);
        if (x >= a.x1 && x <= a.x2 && y >= a.y1 && y <= a.y2) {
            return true;
        }
    }
    return false;
}

void ui_plugs_destroy(void)
{
    for (int i = 0; i < PLUG_BTN_COUNT; i++) {
        if (s_btns[i].timer) {
            lv_timer_delete(s_btns[i].timer);
            s_btns[i].timer = NULL;
        }
        s_btns[i].btn = NULL;
        s_btns[i].bar = NULL;
        s_btns[i].lbl = NULL;
        s_btns[i].state = HOLD_STATE_IDLE;
        s_btns[i].finger_down = false;
    }
    s_scroll_cont = NULL;
    s_n1_status_lbl = NULL;
    s_n2_status_lbl = NULL;
    s_n2_ac_badge = NULL;
    s_n2_ac_lbl = NULL;
}

void ui_plugs_update(const app_state_snapshot_t *snap, bool force)
{
    (void)snap;
    (void)force;
    if (!s_scroll_cont) {
        return;
    }
    refresh_plug_config_state();
}

void ui_plugs_on_matter_event(matter_plug_slot_t slot,
                              matter_plug_cmd_t cmd,
                              matter_plug_evt_t evt)
{
    const char *cmd_str = (cmd == MATTER_PLUG_CMD_ON) ? "ON" :
                          (cmd == MATTER_PLUG_CMD_OFF) ? "OFF" : "CMD";
    char msg[64];

    switch (evt) {
    case MATTER_PLUG_EVT_SENDING:
        snprintf(msg, sizeof(msg), "Sending %s...", cmd_str);
        break;
    case MATTER_PLUG_EVT_RETRYING:
        snprintf(msg, sizeof(msg), "Retrying %s...", cmd_str);
        break;
    case MATTER_PLUG_EVT_SUCCESS:
        snprintf(msg, sizeof(msg), LV_SYMBOL_OK " %s Sent", cmd_str);
        break;
    case MATTER_PLUG_EVT_FAILED:
        snprintf(msg, sizeof(msg), LV_SYMBOL_CLOSE " %s Failed", cmd_str);
        break;
    case MATTER_PLUG_EVT_REJECTED:
        snprintf(msg, sizeof(msg), LV_SYMBOL_WARNING " Blocked (ON Only)");
        break;
    default:
        msg[0] = '\0';
        break;
    }

    if (slot == MATTER_PLUG_NODE1_MACPRO) {
        snprintf(s_n1_feedback, sizeof(s_n1_feedback), "%s", msg);
        if (s_n1_status_lbl) {
            lv_label_set_text(s_n1_status_lbl, s_n1_feedback);
            lv_color_t col = (evt == MATTER_PLUG_EVT_SUCCESS) ? UI_COL_TEAL :
                             (evt == MATTER_PLUG_EVT_FAILED || evt == MATTER_PLUG_EVT_REJECTED) ? UI_COL_CORAL :
                             UI_COL_ACCENT;
            lv_obj_set_style_text_color(s_n1_status_lbl, col, 0);
        }
    } else if (slot == MATTER_PLUG_NODE2_CIRCULATOR) {
        snprintf(s_n2_feedback, sizeof(s_n2_feedback), "%s", msg);
        if (s_n2_status_lbl) {
            lv_label_set_text(s_n2_status_lbl, s_n2_feedback);
            lv_color_t col = (evt == MATTER_PLUG_EVT_SUCCESS) ? UI_COL_TEAL :
                             (evt == MATTER_PLUG_EVT_FAILED) ? UI_COL_CORAL :
                             UI_COL_ACCENT;
            lv_obj_set_style_text_color(s_n2_status_lbl, col, 0);
        }
    }
}
