#pragma once
#include <Arduino.h>

// ============================================================================
// Waveshare ESP32-S3-Touch-LCD-1.83 — Official Verified Pinout
// Verified against:
//   - waveshare/esp32_s3_touch_lcd_1_83 BSP v2.0.0
//   - 78/xiaozhi-esp32 main/boards/waveshare/esp32-s3-touch-lcd-1.83/config.h
//   - waveshareteam/ESP32-S3-Touch-LCD-1.83 examples/arduino/libraries/Mylibrary/pin_config.h
// ============================================================================

// Display: ST7789P 240x284 IPS over SPI
#define PIN_LCD_DC          4
#define PIN_LCD_CS          5
#define PIN_LCD_SCK         6
#define PIN_LCD_MOSI        7
#define PIN_LCD_RST         38
#define PIN_LCD_BL          40
#define LCD_WIDTH           240
#define LCD_HEIGHT          284
#define LCD_SPI_HZ          40000000

// Shared I2C Bus (AXP2101, CST816D, ES8311, ES7210, QMI8658, PCF85063)
#define PIN_I2C_SDA         15
#define PIN_I2C_SCL         14
#define I2C_FREQ_HZ         100000

#define I2C_ADDR_AXP2101    0x34
#define I2C_ADDR_CST816D    0x15
#define I2C_ADDR_ES8311     0x18   // 8-bit 0x30 >> 1
#define I2C_ADDR_ES7210     0x40   // 8-bit 0x80 >> 1
#define I2C_ADDR_QMI8658    0x6B
#define I2C_ADDR_PCF85063   0x51

// Touch Controller: CST816D
#define PIN_TP_RST          39
#define PIN_TP_INT          13     // RTC GPIO! Can wake ESP32-S3 from deep sleep

// Audio I2S (ES8311 Speaker DAC + ES7210 Dual-Mic ADC)
#define PIN_I2S_MCLK        16
#define PIN_I2S_BCLK        9      // SCLK
#define PIN_I2S_WS          45     // LRCK
#define PIN_I2S_DOUT        8      // DSDIN -> ES8311 DAC
#define PIN_I2S_DIN         10     // ASDOUT <- ES7210 ADC
#define PIN_AUDIO_PA_CTRL   46     // HIGH = speaker amplifier enabled

// microSD Card Slot
// Official BSP uses SDMMC 1-bit on CLK=2, CMD=1, D0=3.
// SPI fallback uses MOSI=1, SCK=2, MISO=3, CS=42.
#define PIN_SD_CMD_MOSI     1
#define PIN_SD_CLK_SCK      2
#define PIN_SD_D0_MISO      3
#define PIN_SD_CS           42

// Physical Buttons
#define PIN_BTN_BOOT        0      // Active LOW, RTC GPIO (can wake deep sleep)
#define PIN_BTN_PWR         41     // Non-RTC GPIO; also wired to AXP2101 PWRON
