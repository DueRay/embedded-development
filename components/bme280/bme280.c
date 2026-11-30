#include "bme280.h"
#include "i2c_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "bme280";

/* Регістри */
#define REG_CALIB_TP    0x88    // 0x88..0xA1: T1..T3, P1..P9, H1
#define REG_ID          0xD0
#define REG_RESET       0xE0
#define REG_CALIB_H     0xE1    // 0xE1..0xE7: H2..H6
#define REG_CTRL_HUM    0xF2
#define REG_STATUS      0xF3
#define REG_CTRL_MEAS   0xF4
#define REG_CONFIG      0xF5
#define REG_DATA        0xF7    // 0xF7..0xFE: press[3], temp[3], hum[2]

#define CHIP_ID_BME280  0x60
#define CHIP_ID_BMP280  0x58
#define RESET_CMD       0xB6
#define STATUS_IM_UPDATE 0x01   // копіювання NVM у регістри калібрування

/* Налаштування вимірювань */
#define CTRL_HUM_VAL    0x01                                 // osrs_h = x1
#define CONFIG_VAL      ((0x2 << 5) | (0x2 << 2))            // t_sb = 125 мс, IIR filter = 4
#define CTRL_MEAS_VAL   ((0x2 << 5) | (0x5 << 2) | 0x3)      // osrs_t = x2, osrs_p = x16, normal mode

#define ADC_SKIPPED_20  0x80000  // значення АЦП, якщо вимірювання ще не було
#define ADC_SKIPPED_16  0x8000

typedef struct {
    uint16_t T1; int16_t T2, T3;
    uint16_t P1; int16_t P2, P3, P4, P5, P6, P7, P8, P9;
    uint8_t  H1; int16_t H2; uint8_t H3; int16_t H4, H5; int8_t H6;
} calib_t;

static i2c_bus_dev_t s_dev;
static calib_t s_cal;
static bool s_has_hum;
static bool s_ready;

static inline uint16_t u16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline int16_t  s16le(const uint8_t *p) { return (int16_t)u16le(p); }

static esp_err_t write_reg(uint8_t reg, uint8_t val)
{
    return i2c_bus_write_reg(s_dev, reg, &val, 1);
}

static esp_err_t read_calibration(void)
{
    uint8_t b[26];
    esp_err_t err = i2c_bus_read_reg(s_dev, REG_CALIB_TP, b, sizeof(b));
    if (err != ESP_OK) {
        return err;
    }
    s_cal.T1 = u16le(&b[0]);
    s_cal.T2 = s16le(&b[2]);
    s_cal.T3 = s16le(&b[4]);
    s_cal.P1 = u16le(&b[6]);
    s_cal.P2 = s16le(&b[8]);
    s_cal.P3 = s16le(&b[10]);
    s_cal.P4 = s16le(&b[12]);
    s_cal.P5 = s16le(&b[14]);
    s_cal.P6 = s16le(&b[16]);
    s_cal.P7 = s16le(&b[18]);
    s_cal.P8 = s16le(&b[20]);
    s_cal.P9 = s16le(&b[22]);
    s_cal.H1 = b[25];                 // 0xA1 (0xA0 - резерв)

    if (!s_has_hum) {
        return ESP_OK;
    }
    uint8_t h[7];
    err = i2c_bus_read_reg(s_dev, REG_CALIB_H, h, sizeof(h));
    if (err != ESP_OK) {
        return err;
    }
    s_cal.H2 = s16le(&h[0]);                                         // 0xE1, 0xE2
    s_cal.H3 = h[2];                                                 // 0xE3
    s_cal.H4 = (int16_t)(((int8_t)h[3] * 16) | (h[4] & 0x0F));       // 0xE4[11:4], 0xE5[3:0]
    s_cal.H5 = (int16_t)(((int8_t)h[5] * 16) | (h[4] >> 4));         // 0xE6[11:4], 0xE5[7:4]
    s_cal.H6 = (int8_t)h[6];                                         // 0xE7
    return ESP_OK;
}

esp_err_t bme280_init(uint8_t addr, uint32_t scl_hz)
{
    esp_err_t err;
    s_ready = false;
    if (!s_dev) {
        err = i2c_bus_add_device(addr, scl_hz, &s_dev);
        if (err != ESP_OK) {
            return err;
        }
    }

    uint8_t id = 0;
    err = i2c_bus_read_reg(s_dev, REG_ID, &id, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Датчик 0x%02X не відповідає: %s", addr, esp_err_to_name(err));
        return err;
    }
    if (id == CHIP_ID_BME280) {
        s_has_hum = true;
    } else if (id == CHIP_ID_BMP280) {
        s_has_hum = false;
        ESP_LOGW(TAG, "Це BMP280 (ID 0x58): датчик не вимірює вологість");
    } else {
        ESP_LOGE(TAG, "Невідомий ID чипа: 0x%02X", id);
        return ESP_ERR_NOT_FOUND;
    }

    /* Програмний скид, потім чекаємо копіювання калібрування з NVM */
    err = write_reg(REG_RESET, RESET_CMD);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
    for (int i = 0; i < 20; i++) {
        uint8_t st = 0;
        err = i2c_bus_read_reg(s_dev, REG_STATUS, &st, 1);
        if (err == ESP_OK && !(st & STATUS_IM_UPDATE)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    err = read_calibration();
    if (err != ESP_OK) {
        return err;
    }

    /* Після скиду датчик у sleep mode, тому регістр config приймає запис.
     * ctrl_hum діє тільки після запису ctrl_meas, тому ctrl_meas - останній. */
    if (s_has_hum && (err = write_reg(REG_CTRL_HUM, CTRL_HUM_VAL)) != ESP_OK) {
        return err;
    }
    if ((err = write_reg(REG_CONFIG, CONFIG_VAL)) != ESP_OK) {
        return err;
    }
    if ((err = write_reg(REG_CTRL_MEAS, CTRL_MEAS_VAL)) != ESP_OK) {
        return err;
    }

    /* Перше вимірювання з osrs_t x2, osrs_p x16, osrs_h x1 триває до ~50 мс */
    vTaskDelay(pdMS_TO_TICKS(60));
    s_ready = true;
    ESP_LOGI(TAG, "%s готовий (адреса 0x%02X)", s_has_hum ? "BME280" : "BMP280", addr);
    return ESP_OK;
}

bool bme280_has_humidity(void)
{
    return s_has_hum;
}

/* ---------- компенсація (datasheet BME280, розділ 4.2.3) ---------- */

// Повертає температуру в сотих °C, t_fine потрібен для тиску і вологості
static int32_t compensate_t(int32_t adc_T, int32_t *t_fine)
{
    int32_t var1 = ((((adc_T >> 3) - ((int32_t)s_cal.T1 << 1))) * ((int32_t)s_cal.T2)) >> 11;
    int32_t var2 = (((((adc_T >> 4) - ((int32_t)s_cal.T1)) *
                      ((adc_T >> 4) - ((int32_t)s_cal.T1))) >> 12) * ((int32_t)s_cal.T3)) >> 14;
    *t_fine = var1 + var2;
    return (*t_fine * 5 + 128) >> 8;
}

// Повертає тиск у Па у форматі Q24.8 (значення / 256 = Па)
static uint32_t compensate_p(int32_t adc_P, int32_t t_fine)
{
    int64_t var1 = (int64_t)t_fine - 128000;
    int64_t var2 = var1 * var1 * (int64_t)s_cal.P6;
    var2 = var2 + ((var1 * (int64_t)s_cal.P5) << 17);
    var2 = var2 + (((int64_t)s_cal.P4) << 35);
    var1 = ((var1 * var1 * (int64_t)s_cal.P3) >> 8) + ((var1 * (int64_t)s_cal.P2) << 12);
    var1 = (((((int64_t)1) << 47) + var1)) * ((int64_t)s_cal.P1) >> 33;
    if (var1 == 0) {
        return 0;   // захист від ділення на нуль
    }
    int64_t p = 1048576 - adc_P;
    p = (((p << 31) - var2) * 3125) / var1;
    var1 = (((int64_t)s_cal.P9) * (p >> 13) * (p >> 13)) >> 25;
    var2 = (((int64_t)s_cal.P8) * p) >> 19;
    p = ((p + var1 + var2) >> 8) + (((int64_t)s_cal.P7) << 4);
    return (uint32_t)p;
}

// Повертає вологість у % у форматі Q22.10 (значення / 1024 = %)
static uint32_t compensate_h(int32_t adc_H, int32_t t_fine)
{
    int32_t v = t_fine - 76800;
    v = (((((adc_H << 14) - (((int32_t)s_cal.H4) << 20) - (((int32_t)s_cal.H5) * v)) +
           16384) >> 15) *
         (((((((v * ((int32_t)s_cal.H6)) >> 10) *
              (((v * ((int32_t)s_cal.H3)) >> 11) + 32768)) >> 10) + 2097152) *
           ((int32_t)s_cal.H2) + 8192) >> 14));
    v = v - (((((v >> 15) * (v >> 15)) >> 7) * ((int32_t)s_cal.H1)) >> 4);
    v = v < 0 ? 0 : v;
    v = v > 419430400 ? 419430400 : v;
    return (uint32_t)(v >> 12);
}

esp_err_t bme280_read(bme280_data_t *out)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Пакетне читання гарантує, що всі значення з одного вимірювання */
    uint8_t d[8] = {0};
    esp_err_t err = i2c_bus_read_reg(s_dev, REG_DATA, d, s_has_hum ? 8 : 6);
    if (err != ESP_OK) {
        return err;
    }
    int32_t adc_P = (int32_t)((d[0] << 12) | (d[1] << 4) | (d[2] >> 4));
    int32_t adc_T = (int32_t)((d[3] << 12) | (d[4] << 4) | (d[5] >> 4));
    int32_t adc_H = (int32_t)((d[6] << 8) | d[7]);

    /* Датчик міг перезапуститися (втрата живлення) і перейти в sleep mode */
    if (adc_T == ADC_SKIPPED_20 || adc_P == ADC_SKIPPED_20 ||
        (s_has_hum && adc_H == ADC_SKIPPED_16)) {
        s_ready = false;
        return ESP_ERR_INVALID_RESPONSE;
    }

    int32_t t_fine;
    out->temp_x100 = compensate_t(adc_T, &t_fine);
    out->press_pa  = (compensate_p(adc_P, t_fine) + 128) >> 8;
    out->hum_x100  = s_has_hum ? (compensate_h(adc_H, t_fine) * 100 + 512) >> 10 : 0;
    return ESP_OK;
}
