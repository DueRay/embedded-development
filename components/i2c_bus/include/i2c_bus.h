// Обгортка над шиною I2C (драйвер i2c_master). Одна шина на весь проєкт.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

#define I2C_BUS_TIMEOUT_MS   100     // таймаут однієї транзакції
#define I2C_BUS_REG_MAX_LEN  32      // максимум байтів даних в i2c_bus_write_reg()

typedef i2c_master_dev_handle_t i2c_bus_dev_t;

// Створює шину I2C з внутрішньою підтяжкою SDA і SCL
esp_err_t i2c_bus_init(i2c_port_num_t port, gpio_num_t sda, gpio_num_t scl);

// Додає пристрій на шину. Частота SCL задається окремо для кожного пристрою.
esp_err_t i2c_bus_add_device(uint8_t addr, uint32_t scl_hz, i2c_bus_dev_t *out);

// Перевіряє, чи відповідає пристрій (ACK на адресу)
esp_err_t i2c_bus_probe(uint8_t addr);

// Пише в лог адреси всіх пристроїв, які відповідають
void i2c_bus_scan(void);

// Передає сирі байти однією транзакцією
esp_err_t i2c_bus_write(i2c_bus_dev_t dev, const uint8_t *data, size_t len);

// Пише байт адреси регістра і len байтів даних однією транзакцією
esp_err_t i2c_bus_write_reg(i2c_bus_dev_t dev, uint8_t reg, const uint8_t *data, size_t len);

// Пише байт адреси регістра і читає len байтів (повторний START, одна транзакція)
esp_err_t i2c_bus_read_reg(i2c_bus_dev_t dev, uint8_t reg, uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
