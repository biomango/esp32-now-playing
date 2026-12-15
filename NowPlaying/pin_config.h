#pragma once
// Waveshare ESP32-S3-Touch-AMOLED-1.75 (CO5300, QSPI). Same pins as TamaPoke.
#define LCD_SDIO0 4
#define LCD_SDIO1 5
#define LCD_SDIO2 6
#define LCD_SDIO3 7
#define LCD_SCLK 38
#define LCD_CS 12
#define LCD_RESET 39
#define LCD_WIDTH 466
#define LCD_HEIGHT 466
#define LCD_ROTATION 0

// I2C (PMU AXP2101 comparte bus con tactil y RTC)
#define IIC_SDA 15
#define IIC_SCL 14
#define TP_INT 11
#define TP_RESET 40
#define TOUCH_ADDR_CST820  0x15
#define TOUCH_ADDR_CST9217 0x5A
#define TOUCH_CST820_MIRROR_X  false
#define TOUCH_CST820_MIRROR_Y  false
#define TOUCH_CST9217_MIRROR_X true
#define TOUCH_CST9217_MIRROR_Y true
