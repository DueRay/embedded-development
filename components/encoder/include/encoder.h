// Інкрементальний енкодер з кнопкою (KY-040).
// Квадратурний сигнал рахує апаратний лічильник PCNT у режимі X4.
// Таймер кожні 5 мс перевіряє лічильник і кнопку та кладе події в чергу.
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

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

// Налаштовує PCNT, кнопку і таймер опитування. Повертає чергу подій encoder_event_t.
esp_err_t encoder_init(const encoder_config_t *cfg, QueueHandle_t *out_queue);

// Повертає назву події для логу
const char *encoder_event_name(encoder_event_t ev);

#ifdef __cplusplus
}
#endif
