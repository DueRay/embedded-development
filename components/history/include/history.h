// Історія вимірювань: кільцевий буфер записів у RAM.
// Коли буфер повний, новий запис замінює найстаріший.
// Функції викликає тільки головний цикл, тому захист від одночасного доступу не потрібен.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Запис 10 байт. Значення - цілі числа з фіксованою комою, без float. */
typedef struct __attribute__((packed)) {
    uint32_t timestamp;    // Unix-час, 0 = час невідомий
    int16_t  temp_x100;    // 2315  = 23,15 °C
    uint16_t hum_x100;     // 4560  = 45,60 %
    uint16_t press_x10;    // 10132 = 1013,2 гПа
} record_t;

_Static_assert(sizeof(record_t) == 10, "record_t must be 10 bytes");

// Виділяє буфер на capacity записів (0 = CONFIG_HISTORY_CAPACITY)
esp_err_t history_init(size_t capacity);

// Додає запис. Повертає true, якщо запис замінив найстаріший.
bool history_add(const record_t *rec);

// Кількість записів і ємність буфера
size_t history_count(void);
size_t history_capacity(void);

// Читає запис за номером від новішого: 0 = найновіший
bool history_get_newest(size_t n, record_t *out);

// Копіює до max записів від найстарішого до найновішого. Повертає кількість.
size_t history_copy(record_t *dst, size_t max);

// Видаляє всі записи
void history_clear(void);

#ifdef __cplusplus
}
#endif
