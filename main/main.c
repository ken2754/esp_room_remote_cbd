#include <stdio.h>
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_controller.h"
#include "artwork_mgr.h"
#include "display_drv.h"
#include "lv_jp_font.h"
#include "matter_controller.h"
#include "ui_manager.h"
#include "wifi_mgr.h"

static const char *TAG = "main";

void app_main(void)
{
    /* =====================================================================
     * Low-Inrush Staged Boot Sequence for LCDWIKI ES3C40P (ESP32-S3-N16R8)
     * Prevents USB brownout by staggering RF/Matter/Wi-Fi and turning the
     * TFT backlight PWM on LAST after the first LVGL frame is ready.
     * ===================================================================== */

    /* Stage 1: Rail settle + quiet unused peripherals & keep BL OFF (GPIO45 LOW) */
    vTaskDelay(pdMS_TO_TICKS(300));
    display_drv_early_gpio_init();

    ESP_LOGI(TAG, "=== ESP Room Remote CBD (ES3C40P 4.0\" IPS Touch) ===");
    ESP_LOGI(TAG, "Boot heap: internal=%u B, psram=%u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* Stage 2: NVS configuration & 4bpp flash-mapped Japanese font pack */
    ESP_ERROR_CHECK(app_config_init());

    esp_err_t font_err = lv_jp_font_init();
    if (font_err != ESP_OK) {
        ESP_LOGW(TAG, "JP font partition unavailable (%s); falling back to Montserrat",
                 esp_err_to_name(font_err));
    }

    /* Stage 3: Matter Controller & BLE Commissioner (MUST init BEFORE Wi-Fi & BL) */
    esp_err_t matter_err = matter_controller_init();
    if (matter_err != ESP_OK) {
        ESP_LOGE(TAG, "matter_controller_init failed: %s (continuing without Matter)",
                 esp_err_to_name(matter_err));
    }
    vTaskDelay(pdMS_TO_TICKS(300));

    /* Stage 4: Wi-Fi STA bring-up (always starts STA so on-device scan works on first boot) */
    esp_err_t wifi_err = wifi_mgr_init();
    if (wifi_err == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "No Wi-Fi credentials configured; standalone Wi-Fi setup will open");
    } else if (wifi_err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_mgr_init returned: %s", esp_err_to_name(wifi_err));
    }
    vTaskDelay(pdMS_TO_TICKS(250));

    /* Stage 5: Display + FT6336U Touch + LVGL v9 + Artwork Pipeline + UI (BL still OFF) */
    uint8_t rot = (uint8_t)app_config_get_rotation();
    ESP_ERROR_CHECK(display_drv_init(rot));

    int disp_w = 320;
    int disp_h = 480;
    display_drv_get_res(&disp_w, &disp_h);

    esp_err_t art_err = artwork_mgr_init(disp_w, disp_h);
    if (art_err != ESP_OK) {
        ESP_LOGE(TAG, "artwork_mgr_init failed: %s", esp_err_to_name(art_err));
    }

    ESP_ERROR_CHECK(ui_manager_init());

    /* Turn TFT backlight ON LAST with smooth PWM fade */
    uint8_t active_bri = (uint8_t)app_config_get_active_brightness();
    display_drv_set_backlight_pct(active_bri, true);

    /* Stage 6: Start Sonos / Matter / ECHONET Lite backend controller */
    ESP_ERROR_CHECK(app_controller_start());

    ESP_LOGI(TAG, "Startup complete (rot=%u %dx%d, bl=%u%%, int_free=%u B, psram_free=%u B)",
             (unsigned)rot, disp_w, disp_h, (unsigned)active_bri,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
