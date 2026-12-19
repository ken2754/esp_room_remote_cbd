#pragma once

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"

/* =========================================================================
 * LCDWIKI ES3C40P (4.0" 320x480 IPS, ESP32-S3-N16R8) Hardware Pinout
 * ========================================================================= */

/* Display: ST7796S (320x480 native portrait IPS, 4-wire SPI on SPI2_HOST) */
#define BOARD_LCD_SPI_HOST      SPI2_HOST
#define BOARD_LCD_PIN_CS        GPIO_NUM_10
#define BOARD_LCD_PIN_MOSI      GPIO_NUM_11
#define BOARD_LCD_PIN_SCLK      GPIO_NUM_12
#define BOARD_LCD_PIN_MISO      GPIO_NUM_13
#define BOARD_LCD_PIN_DC        GPIO_NUM_46   /* Strapping pin: weak pull-down at reset */
#define BOARD_LCD_PIN_RST       GPIO_NUM_NC   /* Tied to CHIP_PU / RC reset */
#define BOARD_LCD_PIN_BL        GPIO_NUM_45   /* VDD_SPI strapping pin: Active-HIGH PWM, keep LOW at boot */

#define BOARD_LCD_NATIVE_W      320
#define BOARD_LCD_NATIVE_H      480

#ifdef CONFIG_ROOM_REMOTE_LCD_SPI_CLK_MHZ
#define BOARD_LCD_PIXEL_CLK_HZ  (CONFIG_ROOM_REMOTE_LCD_SPI_CLK_MHZ * 1000 * 1000)
#else
#define BOARD_LCD_PIXEL_CLK_HZ  (40 * 1000 * 1000)
#endif

/* Touch: FT6336U Capacitive Touch (shared I2C_NUM_0 @ 400 kHz, addr 0x38) */
#define BOARD_I2C_PORT          I2C_NUM_0
#define BOARD_I2C_PIN_SCL       GPIO_NUM_15
#define BOARD_I2C_PIN_SDA       GPIO_NUM_16
#define BOARD_I2C_CLK_HZ        400000

#define BOARD_TP_PIN_INT        GPIO_NUM_17   /* Active-LOW interrupt */
#define BOARD_TP_PIN_RST        GPIO_NUM_18   /* Active-LOW reset */

/* Unused onboard peripherals (driven to safe quiescent levels at early boot) */
#define BOARD_AUDIO_PIN_PA_EN   GPIO_NUM_1    /* FM8002E shutdown: LOW = enabled, HIGH = muted */
#define BOARD_PIN_RGB_LED       GPIO_NUM_42   /* WS2812 RGB LED data: keep LOW when unused */
#define BOARD_PIN_BOOT_BTN      GPIO_NUM_0
#define BOARD_PIN_BAT_ADC       GPIO_NUM_9    /* Battery voltage ADC1_CH8 */

/* Reserved GPIOs (DO NOT USE):
 *   GPIO26-32 : Internal 16MB QSPI Flash
 *   GPIO33-37 : Internal 8MB Octal PSRAM (OPI)
 *   GPIO19-20 : Native USB-JTAG / USB-Serial
 *   GPIO4-8   : ES8311 I2S audio codec
 *   GPIO38-41, 47-48 : 4-bit MicroSD slot
 */
