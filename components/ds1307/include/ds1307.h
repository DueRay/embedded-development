// Драйвер годинника реального часу DS1307: читання і запис часу,
// перетворення в Unix-час і назад. Часовий пояс не враховується:
// Unix-час рахується від показів годинника, як від UTC.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DS1307_ADDR       0x68
#define DS1307_MAX_SCL_HZ 100000    // DS1307 підтримує тільки Standard mode (100 кГц)

typedef struct {
    uint16_t year;      // 2000..2099
    uint8_t  month;     // 1..12
    uint8_t  day;       // 1..31
    uint8_t  hour;      // 0..23
    uint8_t  min;       // 0..59
    uint8_t  sec;       // 0..59
} ds1307_time_t;

// Додає годинник на шину I2C
esp_err_t ds1307_init(uint32_t scl_hz);

// Читає час. *halted = true, якщо годинник зупинений (біт CH = 1).
// Правильність даних перевіряє ds1307_time_is_valid().
// Код помилки означає, що годинник не відповідає по I2C.
esp_err_t ds1307_get_time(ds1307_time_t *t, bool *halted);

// Записує час (24-годинний режим) і запускає годинник (CH = 0)
esp_err_t ds1307_set_time(const ds1307_time_t *t);

// true, якщо всі поля в допустимих межах
bool ds1307_time_is_valid(const ds1307_time_t *t);

// Кількість днів у місяці
uint8_t ds1307_days_in_month(uint16_t year, uint8_t month);

// Перетворення в Unix-час (секунди від 1970-01-01 00:00:00) і назад
uint32_t ds1307_to_unix(const ds1307_time_t *t);
void ds1307_from_unix(uint32_t ts, ds1307_time_t *t);

#ifdef __cplusplus
}
#endif
