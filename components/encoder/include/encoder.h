// Інкрементальний енкодер з кнопкою (KY-040).
// Квадратурний сигнал рахує апаратний лічильник PCNT у режимі X4.
// Головний цикл викликає encoder_poll(): функція читає лічильник і кнопку без очікування.
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ENC_CW,      // один клік за годинниковою стрілкою
    ENC_CCW,     // один клік проти годинникової стрілки
    ENC_PRESS,   // натискання кнопки (після антибрязкоту)
} encoder_event_t;

typedef struct {
    gpio_num_t pin_a;            // CLK
    gpio_num_t pin_b;            // DT
    gpio_num_t pin_sw;           // кнопка, натиснута = 0
    int edges_per_detent;        // фронтів A+B на один клік: 4 (повний цикл) або 2 (пів циклу)
    bool reverse;                // поміняти CW і CCW місцями
} encoder_config_t;

// Налаштовує PCNT і кнопку
esp_err_t encoder_init(const encoder_config_t *cfg);

// Перевіряє лічильник і кнопку, не чекає. Викликати з головного циклу кожні 5-20 мс.
// Повертає true і одну подію в *ev. Якщо подій кілька, викликайте, поки не поверне false.
// Повороти між викликами не губляться: їх рахує апаратний лічильник.
bool encoder_poll(encoder_event_t *ev);

// Повертає назву події для логу
const char *encoder_event_name(encoder_event_t ev);

#ifdef __cplusplus
}
#endif
