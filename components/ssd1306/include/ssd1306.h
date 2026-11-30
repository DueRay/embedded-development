// Драйвер OLED-дисплея SSD1306 128x64 по I2C: буфер кадру в RAM і вивід тексту.
// Усі функції малювання змінюють тільки буфер. ssd1306_flush() передає буфер на дисплей.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SSD1306_WIDTH    128
#define SSD1306_HEIGHT   64

#define SSD1306_FONT_W   5      // ширина символу, px
#define SSD1306_FONT_H   7      // висота символу, px
#define SSD1306_CHAR_W   6      // крок символу (5 px + 1 px проміжок)

#define SSD1306_DEGREE   "\x7F" // символ градуса в шрифті

// Додає дисплей на шину і передає послідовність ініціалізації
esp_err_t ssd1306_init(uint8_t addr, uint32_t scl_hz);

// Очищає буфер кадру
void ssd1306_clear(void);

// Вмикає (on = true) або вимикає один піксель
void ssd1306_pixel(int x, int y, bool on);

// Заповнює прямокутник
void ssd1306_fill_rect(int x, int y, int w, int h, bool on);

// Інвертує пікселі прямокутника
void ssd1306_invert_rect(int x, int y, int w, int h);

// Горизонтальна лінія
void ssd1306_hline(int x, int y, int w, bool on);

// Малює текст. scale: 1 = 5x7, 2 = 10x14. on = false дає чорний текст на білому фоні.
// Повертає координату x після останнього символу.
int ssd1306_text(int x, int y, const char *s, int scale, bool on);

// Малює текст по центру екрана по горизонталі
void ssd1306_text_center(int y, const char *s, int scale, bool on);

// Ширина тексту в пікселях
int ssd1306_text_width(const char *s, int scale);

// Передає буфер кадру на дисплей
esp_err_t ssd1306_flush(void);

#ifdef __cplusplus
}
#endif
