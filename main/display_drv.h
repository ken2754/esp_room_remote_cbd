#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DISP_NORMAL = 0,
    DISP_DIM    = 1,
    DISP_OFF    = 2,
} display_power_state_t;

typedef void (*display_wake_cb_t)(void *ctx);

/**
 * @brief Drive safe early-boot GPIO states before RF/Wi-Fi/BLE bring-up:
 *        - GPIO1 (FM8002E PA_EN, active-LOW) -> HIGH (amp muted/shutdown)
 *        - GPIO42 (WS2812 RGB LED)           -> LOW
 *        - GPIO45 (TFT_BL strapping pin)     -> LOW (backlight off)
 */
void display_drv_early_gpio_init(void);

/**
 * @brief Initialize ES3C40P display (ST7796S SPI2 320x480), touch (FT6336U I2C0),
 *        LEDC PWM backlight (initially 0% duty), LVGL v9 port, and wake-touch wrapper.
 * @param rotation Initial display rotation (0=0 deg, 1=90 deg, 2=180 deg, 3=270 deg).
 */
esp_err_t display_drv_init(uint8_t rotation);

/**
 * @brief Register an optional callback invoked inside the LVGL thread when a touch
 *        wakes the display from DISP_DIM or DISP_OFF. The waking touch is swallowed
 *        until finger release so buttons underneath are never accidentally pressed.
 */
void display_drv_set_wake_cb(display_wake_cb_t cb, void *ctx);

/**
 * @brief Set TFT backlight PWM brightness (0..100%).
 * @param pct    Target brightness percentage (0..100).
 * @param smooth If true, smoothly fades via LEDC timer; if false, applies immediately.
 */
void display_drv_set_backlight_pct(uint8_t pct, bool smooth);

/**
 * @brief Get the current target backlight brightness percentage (0..100).
 */
uint8_t display_drv_get_backlight_pct(void);

/**
 * @brief Set logical display power state (DISP_NORMAL, DISP_DIM, DISP_OFF).
 *        Note: Backlight brightness level is controlled via display_drv_set_backlight_pct().
 */
void display_drv_set_power_state(display_power_state_t state);

/**
 * @brief Get current logical display power state.
 */
display_power_state_t display_drv_get_power_state(void);

/**
 * @brief Return elapsed milliseconds since the last touch activity (or reset_idle).
 */
uint32_t display_drv_get_idle_ms(void);

/**
 * @brief Reset the idle timer to now.
 */
void display_drv_reset_idle(void);

/**
 * @brief Apply display rotation (0=0 deg Portrait, 1=90 deg Landscape,
 *        2=180 deg Portrait Inv, 3=270 deg Landscape Inv).
 *        LVGL v9 automatically rotates FT6336U touch coordinates to match.
 */
void display_drv_set_rotation(uint8_t rot);

/**
 * @brief Get current rotation index (0..3).
 */
uint8_t display_drv_get_rotation(void);

/**
 * @brief Get the LVGL display handle created by esp_lvgl_port.
 */
lv_display_t *display_drv_get_disp(void);

/**
 * @brief Get the LVGL pointer input device handle (FT6336U touch).
 */
lv_indev_t *display_drv_get_indev(void);

/**
 * @brief Get active logical screen width and height for the current rotation.
 */
void display_drv_get_res(int *w, int *h);

/**
 * @brief Get the shared IDF v5 I2C master bus handle (I2C_NUM_0, SCL=15, SDA=16).
 */
i2c_master_bus_handle_t display_drv_get_i2c_bus(void);

#ifdef __cplusplus
}
#endif
