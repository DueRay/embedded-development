// Драйвер датчика BME280 по I2C: ініціалізація, читання калібрувальних
// коефіцієнтів і цілочисельна компенсація за формулами з datasheet Bosch.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BME280_ADDR_LOW   0x76    // SDO = GND
#define BME280_ADDR_HIGH  0x77    // SDO = VDD

typedef struct {
    int32_t  temp_x100;   // температура в сотих °C (2315 = 23,15 °C)
    uint32_t hum_x100;    // вологість у сотих % (4560 = 45,60 %)
    uint32_t press_pa;    // тиск у Па (101320 = 1013,20 гПа)
} bme280_data_t;

// Додає датчик на шину (тільки перший раз), перевіряє ID, робить програмний
// скид, читає калібрування і запускає нормальний режим вимірювань.
// Функцію можна викликати повторно після помилки, щоб відновити датчик.
esp_err_t bme280_init(uint8_t addr, uint32_t scl_hz);

// Читає останні виміри і робить компенсацію
esp_err_t bme280_read(bme280_data_t *out);

// false, якщо на шині BMP280 (той самий датчик без вологості)
bool bme280_has_humidity(void);

#ifdef __cplusplus
}
#endif
