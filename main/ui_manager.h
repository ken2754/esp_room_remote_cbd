#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Build the root LVGL v9 touch UI (4-tab navigation, Now Playing,
 *        Favorites, Dual Smart Plugs, Standalone Settings), register Matter
 *        and display-wake hooks, and start the 100ms UI sync/sleep timer.
 *
 * Call after display_drv_init() and artwork_mgr_init(), while the TFT
 * backlight is still OFF for a glitch-free first frame.
 */
esp_err_t ui_manager_init(void);

/**
 * @brief Rebuild all screen layouts for the current logical display resolution
 *        (e.g. after 0/90/180/270 rotation change). Must be called from the
 *        LVGL thread (or with lvgl_port_lock held).
 */
void ui_manager_relayout(void);

/**
 * @brief Display a brief floating toast notification at the top of the screen.
 *        Safe to call from any thread (deferred to LVGL timer if needed).
 */
void ui_manager_show_toast(const char *msg);

#ifdef __cplusplus
}
#endif
