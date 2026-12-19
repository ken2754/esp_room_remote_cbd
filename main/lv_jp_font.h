#pragma once

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Memory-map the 'fonts' flash partition (EPDF v2 4bpp anti-aliased Japanese font pack)
 *        and bind LVGL v9 font descriptors with Montserrat fallbacks for LV_SYMBOL_* icons.
 *        If the partition is missing or empty, returns ESP_ERR_NOT_FOUND and the getters
 *        gracefully fall back to built-in lv_font_montserrat_{16,20,24}.
 */
esp_err_t lv_jp_font_init(void);

/**
 * @brief 16px Regular Japanese + ASCII/Latin font (fallback: lv_font_montserrat_16).
 */
const lv_font_t *lv_jp_font_16(void);

/**
 * @brief 20px Regular Japanese + ASCII/Latin font (fallback: lv_font_montserrat_20).
 */
const lv_font_t *lv_jp_font_20(void);

/**
 * @brief 26px Bold Japanese + ASCII/Latin font (fallback: lv_font_montserrat_24).
 */
const lv_font_t *lv_jp_font_26_bold(void);

#ifdef __cplusplus
}
#endif
