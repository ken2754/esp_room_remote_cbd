#include "display_drv.h"
#include "board_pins.h"
#include "app_config.h"

#include <string.h>
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_lcd_io_i2c.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st7796.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "display_drv";

#define BL_LEDC_TIMER       LEDC_TIMER_0
#define BL_LEDC_MODE        LEDC_LOW_SPEED_MODE
#define BL_LEDC_CHANNEL     LEDC_CHANNEL_0
#define BL_LEDC_DUTY_RES    LEDC_TIMER_10_BIT
#define BL_LEDC_MAX_DUTY    ((1U << 10) - 1U) /* 1023 */
#define BL_FADE_STEP_MS     20
#define BL_FADE_STEP_PCT    4

/* Single 48-line internal DMA draw buffer (320*48 = 15,360 px = 30.7 KB):
 * Fits an entire 34px-tall jp_26_bold scrolling title line in ONE atomic SPI DMA
 * burst in both Portrait (292x34=9,928px) and Landscape (448x34=15,232px),
 * eliminating horizontal upper/lower character tearing while saving SRAM vs 2x36. */
#define LCD_DRAW_BUF_LINES  48
#define LCD_DRAW_BUF_PIXELS (BOARD_LCD_NATIVE_W * LCD_DRAW_BUF_LINES)

static portMUX_TYPE s_drv_lock = portMUX_INITIALIZER_UNLOCKED;

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static esp_lcd_panel_io_handle_t s_lcd_io = NULL;
static esp_lcd_panel_handle_t s_lcd_panel = NULL;
static esp_lcd_touch_handle_t s_touch_handle = NULL;
static lv_display_t *s_disp = NULL;
static lv_indev_t *s_indev = NULL;
static lv_indev_read_cb_t s_orig_touch_read_cb = NULL;

static esp_timer_handle_t s_bl_fade_timer = NULL;
static bool s_bl_initialized = false;
static uint8_t s_cur_bl_pct = 0;
static uint8_t s_target_bl_pct = 0;

static display_power_state_t s_power_state = DISP_NORMAL;
static uint8_t s_rotation = 0;
static int64_t s_last_touch_ms = 0;
static bool s_swallow_until_release = false;

static display_wake_cb_t s_wake_cb = NULL;
static void *s_wake_cb_ctx = NULL;

static inline int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static uint32_t pct_to_gamma_duty(uint8_t pct)
{
    if (pct == 0) {
        return 0;
    }
    if (pct >= 100) {
        return BL_LEDC_MAX_DUTY;
    }
    /* Gentle perceptual curve (blend linear + quadratic) so 10-20% is genuinely dim yet smooth */
    uint32_t linear = ((uint32_t)pct * BL_LEDC_MAX_DUTY) / 100U;
    uint32_t quad = ((uint32_t)pct * (uint32_t)pct * BL_LEDC_MAX_DUTY) / 10000U;
    uint32_t duty = (linear + 2U * quad) / 3U;
    if (duty < 8U) {
        duty = 8U;
    }
    return duty;
}

static void apply_bl_hw_pct(uint8_t pct)
{
    if (!s_bl_initialized) {
        return;
    }
    uint32_t duty = pct_to_gamma_duty(pct);
    ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, duty);
    ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL);
}

static void bl_fade_timer_cb(void *arg)
{
    (void)arg;
    uint8_t cur, target;
    bool done = false;

    portENTER_CRITICAL(&s_drv_lock);
    cur = s_cur_bl_pct;
    target = s_target_bl_pct;
    if (cur < target) {
        uint8_t diff = target - cur;
        cur = (diff <= BL_FADE_STEP_PCT) ? target : (uint8_t)(cur + BL_FADE_STEP_PCT);
    } else if (cur > target) {
        uint8_t diff = cur - target;
        cur = (diff <= BL_FADE_STEP_PCT) ? target : (uint8_t)(cur - BL_FADE_STEP_PCT);
    }
    s_cur_bl_pct = cur;
    done = (cur == target);
    portEXIT_CRITICAL(&s_drv_lock);

    apply_bl_hw_pct(cur);

    if (done && s_bl_fade_timer) {
        esp_timer_stop(s_bl_fade_timer);
    }
}

void display_drv_early_gpio_init(void)
{
    /* 1. Mute unused FM8002E speaker amp (GPIO1 active-LOW enable -> HIGH shutdown) */
    gpio_config_t pa_cfg = {
        .pin_bit_mask = (1ULL << BOARD_AUDIO_PIN_PA_EN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pa_cfg);
    gpio_set_level(BOARD_AUDIO_PIN_PA_EN, 1);

    /* 2. Keep unused WS2812 RGB LED data pin LOW */
    gpio_config_t led_cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_RGB_LED),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&led_cfg);
    gpio_set_level(BOARD_PIN_RGB_LED, 0);

    /* 3. Keep TFT backlight (GPIO45, VDD_SPI strapping pin) OFF until late boot */
    gpio_config_t bl_cfg = {
        .pin_bit_mask = (1ULL << BOARD_LCD_PIN_BL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&bl_cfg);
    gpio_set_level(BOARD_LCD_PIN_BL, 0);
}

static void touch_read_wrapper_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    if (s_orig_touch_read_cb) {
        s_orig_touch_read_cb(indev, data);
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    int64_t t_ms = now_ms();

    if (data->state == LV_INDEV_STATE_PRESSED) {
        portENTER_CRITICAL(&s_drv_lock);
        s_last_touch_ms = t_ms;
        bool swallowing = s_swallow_until_release;
        display_power_state_t pwr = s_power_state;
        portEXIT_CRITICAL(&s_drv_lock);

        if (swallowing) {
            /* Swallow continuous hold of the waking finger */
            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }

        if (pwr != DISP_NORMAL) {
            /* First touch while DIM or OFF: wake display and swallow event until release */
            display_wake_cb_t cb = NULL;
            void *cb_ctx = NULL;
            portENTER_CRITICAL(&s_drv_lock);
            s_swallow_until_release = true;
            s_power_state = DISP_NORMAL;
            cb = s_wake_cb;
            cb_ctx = s_wake_cb_ctx;
            portEXIT_CRITICAL(&s_drv_lock);

            display_drv_set_backlight_pct((uint8_t)app_config_get_active_brightness(), true);
            if (cb) {
                cb(cb_ctx);
            }

            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
    } else {
        portENTER_CRITICAL(&s_drv_lock);
        if (s_swallow_until_release) {
            s_swallow_until_release = false;
            s_last_touch_ms = t_ms;
        }
        portEXIT_CRITICAL(&s_drv_lock);
    }
}

esp_err_t display_drv_init(uint8_t rotation)
{
    if (s_disp != NULL) {
        return ESP_OK;
    }

    s_last_touch_ms = now_ms();

    /* 1. LEDC PWM Backlight (GPIO45, Active-HIGH, starts at 0% duty) */
    ledc_timer_config_t timer_cfg = {
        .speed_mode = BL_LEDC_MODE,
        .duty_resolution = BL_LEDC_DUTY_RES,
        .timer_num = BL_LEDC_TIMER,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    ledc_channel_config_t ch_cfg = {
        .gpio_num = BOARD_LCD_PIN_BL,
        .speed_mode = BL_LEDC_MODE,
        .channel = BL_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));
    s_bl_initialized = true;
    s_cur_bl_pct = 0;
    s_target_bl_pct = 0;

    const esp_timer_create_args_t fade_args = {
        .callback = bl_fade_timer_cb,
        .name = "bl_fade",
    };
    ESP_ERROR_CHECK(esp_timer_create(&fade_args, &s_bl_fade_timer));

    /* 2. Shared IDF v5 I2C Master Bus (I2C_NUM_0, SCL=15, SDA=16) */
    i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = BOARD_I2C_PORT,
        .sda_io_num = BOARD_I2C_PIN_SDA,
        .scl_io_num = BOARD_I2C_PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_cfg, &s_i2c_bus));

    /* 3. SPI2 Bus & ST7796S Display Panel (320x480 IPS) */
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = BOARD_LCD_PIN_MOSI,
        .miso_io_num = BOARD_LCD_PIN_MISO,
        .sclk_io_num = BOARD_LCD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_DRAW_BUF_PIXELS * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(BOARD_LCD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = BOARD_LCD_PIN_DC,
        .cs_gpio_num = BOARD_LCD_PIN_CS,
        .pclk_hz = BOARD_LCD_PIXEL_CLK_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t)BOARD_LCD_SPI_HOST, &io_cfg, &s_lcd_io));

#ifdef CONFIG_ROOM_REMOTE_LCD_BGR_ORDER
    lcd_rgb_element_order_t color_order = LCD_RGB_ELEMENT_ORDER_BGR;
#else
    lcd_rgb_element_order_t color_order = LCD_RGB_ELEMENT_ORDER_RGB;
#endif

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BOARD_LCD_PIN_RST,
        .rgb_ele_order = color_order,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7796(s_lcd_io, &panel_cfg, &s_lcd_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_lcd_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_lcd_panel));

#ifdef CONFIG_ROOM_REMOTE_LCD_INVERT_COLOR
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_lcd_panel, true));
#else
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_lcd_panel, false));
#endif
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_lcd_panel, true));

    /* 4. FT6336U Capacitive Touch (I2C addr 0x38, native portrait 320x480) */
    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    tp_io_cfg.scl_speed_hz = BOARD_I2C_CLK_HZ;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c_v2(s_i2c_bus, &tp_io_cfg, &tp_io_handle));

    esp_lcd_touch_config_t tp_cfg = {
        .x_max = BOARD_LCD_NATIVE_W,
        .y_max = BOARD_LCD_NATIVE_H,
        .rst_gpio_num = BOARD_TP_PIN_RST,
        .int_gpio_num = BOARD_TP_PIN_INT,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
    };
    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, &s_touch_handle));

    /* 5. LVGL v9 Port (pinned to Core 1 so Wi-Fi/BLE/Matter IRQs on Core 0 don't stutter scroll) */
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_stack = 8192;
    lvgl_cfg.task_priority = 4;
    lvgl_cfg.task_affinity = 1;
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = s_lcd_io,
        .panel_handle = s_lcd_panel,
        .buffer_size = LCD_DRAW_BUF_PIXELS,
        .double_buffer = false,
        .hres = BOARD_LCD_NATIVE_W,
        .vres = BOARD_LCD_NATIVE_H,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = {
            .swap_xy = false,
            .mirror_x = true,
            .mirror_y = false,
        },
        .flags = {
            .buff_dma = true,
            .swap_bytes = true,
        },
    };
    s_disp = lvgl_port_add_disp(&disp_cfg);
    if (!s_disp) {
        ESP_LOGE(TAG, "lvgl_port_add_disp failed");
        return ESP_FAIL;
    }

    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = s_disp,
        .handle = s_touch_handle,
    };
    s_indev = lvgl_port_add_touch(&touch_cfg);
    if (!s_indev) {
        ESP_LOGE(TAG, "lvgl_port_add_touch failed");
        return ESP_FAIL;
    }

    /* Wrap esp_lvgl_port's touch read callback to absorb waking touches cleanly */
    if (lvgl_port_lock(0)) {
        s_orig_touch_read_cb = lv_indev_get_read_cb(s_indev);
        lv_indev_set_read_cb(s_indev, touch_read_wrapper_cb);
        lvgl_port_unlock();
    }

    display_drv_set_rotation(rotation);

    ESP_LOGI(TAG, "ES3C40P display (ST7796S %dx%d @ %d MHz) & FT6336U touch initialized (rot=%u)",
             BOARD_LCD_NATIVE_W, BOARD_LCD_NATIVE_H,
             BOARD_LCD_PIXEL_CLK_HZ / (1000 * 1000), (unsigned)s_rotation);
    return ESP_OK;
}

void display_drv_set_wake_cb(display_wake_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_drv_lock);
    s_wake_cb = cb;
    s_wake_cb_ctx = ctx;
    portEXIT_CRITICAL(&s_drv_lock);
}

void display_drv_set_backlight_pct(uint8_t pct, bool smooth)
{
    if (pct > 100) {
        pct = 100;
    }

    if (!smooth || !s_bl_fade_timer) {
        if (s_bl_fade_timer) {
            esp_timer_stop(s_bl_fade_timer);
        }
        portENTER_CRITICAL(&s_drv_lock);
        s_cur_bl_pct = pct;
        s_target_bl_pct = pct;
        portEXIT_CRITICAL(&s_drv_lock);
        apply_bl_hw_pct(pct);
        return;
    }

    bool already_there = false;
    portENTER_CRITICAL(&s_drv_lock);
    s_target_bl_pct = pct;
    already_there = (s_cur_bl_pct == pct);
    portEXIT_CRITICAL(&s_drv_lock);

    if (already_there) {
        esp_timer_stop(s_bl_fade_timer);
        return;
    }

    if (!esp_timer_is_active(s_bl_fade_timer)) {
        esp_timer_start_periodic(s_bl_fade_timer, (uint64_t)BL_FADE_STEP_MS * 1000ULL);
    }
}

uint8_t display_drv_get_backlight_pct(void)
{
    uint8_t pct;
    portENTER_CRITICAL(&s_drv_lock);
    pct = s_target_bl_pct;
    portEXIT_CRITICAL(&s_drv_lock);
    return pct;
}

void display_drv_set_power_state(display_power_state_t state)
{
    portENTER_CRITICAL(&s_drv_lock);
    s_power_state = state;
    if (state == DISP_NORMAL) {
        s_last_touch_ms = now_ms();
    }
    portEXIT_CRITICAL(&s_drv_lock);
}

display_power_state_t display_drv_get_power_state(void)
{
    display_power_state_t st;
    portENTER_CRITICAL(&s_drv_lock);
    st = s_power_state;
    portEXIT_CRITICAL(&s_drv_lock);
    return st;
}

uint32_t display_drv_get_idle_ms(void)
{
    int64_t last;
    portENTER_CRITICAL(&s_drv_lock);
    last = s_last_touch_ms;
    portEXIT_CRITICAL(&s_drv_lock);

    int64_t diff = now_ms() - last;
    return (diff > 0) ? (uint32_t)diff : 0U;
}

void display_drv_reset_idle(void)
{
    portENTER_CRITICAL(&s_drv_lock);
    s_last_touch_ms = now_ms();
    portEXIT_CRITICAL(&s_drv_lock);
}

void display_drv_set_rotation(uint8_t rot)
{
    rot &= 3U;
    s_rotation = rot;

    if (!s_disp) {
        return;
    }

    lv_display_rotation_t lv_rot = LV_DISPLAY_ROTATION_0;
    switch (rot) {
    case 0: lv_rot = LV_DISPLAY_ROTATION_0;   break;
    case 1: lv_rot = LV_DISPLAY_ROTATION_90;  break;
    case 2: lv_rot = LV_DISPLAY_ROTATION_180; break;
    case 3: lv_rot = LV_DISPLAY_ROTATION_270; break;
    default: break;
    }

    if (lvgl_port_lock(0)) {
        lv_display_set_rotation(s_disp, lv_rot);
        lvgl_port_unlock();
    }
}

uint8_t display_drv_get_rotation(void)
{
    return s_rotation;
}

lv_display_t *display_drv_get_disp(void)
{
    return s_disp;
}

lv_indev_t *display_drv_get_indev(void)
{
    return s_indev;
}

void display_drv_get_res(int *w, int *h)
{
    bool landscape = (s_rotation == 1 || s_rotation == 3);
    if (w) {
        *w = landscape ? BOARD_LCD_NATIVE_H : BOARD_LCD_NATIVE_W;
    }
    if (h) {
        *h = landscape ? BOARD_LCD_NATIVE_W : BOARD_LCD_NATIVE_H;
    }
}

i2c_master_bus_handle_t display_drv_get_i2c_bus(void)
{
    return s_i2c_bus;
}
