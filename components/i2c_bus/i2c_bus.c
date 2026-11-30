#include <string.h>
#include "i2c_bus.h"
#include "esp_log.h"

static const char *TAG = "i2c_bus";

static i2c_master_bus_handle_t s_bus;

esp_err_t i2c_bus_init(i2c_port_num_t port, gpio_num_t sda, gpio_num_t scl)
{
    if (s_bus) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_master_bus_config_t cfg = {
        .i2c_port = port,
        .sda_io_num = sda,
        .scl_io_num = scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,                  // фільтр коротких завад на лініях
        .flags.enable_internal_pullup = true,    // модулі зазвичай мають свої резистори 4.7 кОм
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err == ESP_OK) {
        /* Драйвер пише "I2C transaction failed" на кожну невдалу транзакцію. Якщо пристрій
         * відключено, це сотні рядків у консолі. Драйвери компонентів повертають коди помилок,
         * а застосунок пише в лог тільки зміну стану. */
        esp_log_level_set("i2c.master", ESP_LOG_NONE);
        ESP_LOGI(TAG, "Шина I2C%d: SDA=GPIO%d, SCL=GPIO%d", (int)port, sda, scl);
    }
    return err;
}

esp_err_t i2c_bus_add_device(uint8_t addr, uint32_t scl_hz, i2c_bus_dev_t *out)
{
    if (!s_bus) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = scl_hz,
    };
    return i2c_master_bus_add_device(s_bus, &dev, out);
}

esp_err_t i2c_bus_probe(uint8_t addr)
{
    if (!s_bus) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_probe(s_bus, addr, I2C_BUS_TIMEOUT_MS);
}

void i2c_bus_scan(void)
{
    int found = 0;
    for (uint8_t a = 0x08; a < 0x78; a++) {
        if (i2c_bus_probe(a) == ESP_OK) {
            ESP_LOGI(TAG, "Знайдено пристрій: 0x%02X", a);
            found++;
        }
    }
    if (found == 0) {
        ESP_LOGW(TAG, "На шині немає жодного пристрою");
    }
}

esp_err_t i2c_bus_write(i2c_bus_dev_t dev, const uint8_t *data, size_t len)
{
    return i2c_master_transmit(dev, data, len, I2C_BUS_TIMEOUT_MS);
}

esp_err_t i2c_bus_write_reg(i2c_bus_dev_t dev, uint8_t reg, const uint8_t *data, size_t len)
{
    if (len > I2C_BUS_REG_MAX_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t buf[1 + I2C_BUS_REG_MAX_LEN];
    buf[0] = reg;
    if (len) {
        memcpy(&buf[1], data, len);
    }
    return i2c_master_transmit(dev, buf, len + 1, I2C_BUS_TIMEOUT_MS);
}

esp_err_t i2c_bus_read_reg(i2c_bus_dev_t dev, uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, data, len, I2C_BUS_TIMEOUT_MS);
}
