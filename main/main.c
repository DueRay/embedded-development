#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"

#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"

static const char *TAG = "clock";

/* ---------- Конфігурація ---------- */
#define I2C_PORT        I2C_NUM_0
#define PIN_SDA         GPIO_NUM_8
#define PIN_SCL         GPIO_NUM_9
#define I2C_FREQ_HZ     100000          /* DS1307 максимум 100 кГц */

#define OLED_ADDR       0x3C
#define OLED_W          128
#define OLED_H          64

#define DS1307_ADDR     0x68
#define DS1307_REG_SEC  0x00

/* BME280 на тій самій шині I2C, що й OLED і DS1307 */
#define BME280_ADDR_LOW     0x76        /* SDO = GND */
#define BME280_ADDR_HIGH    0x77        /* SDO = VDD */

/* Періоди опитування (esp_timer, без vTaskDelay у циклі) */
#define RTC_PERIOD_MS   200             /* 5 разів/с -> секунда змінюється вчасно */
#define BME_PERIOD_MS   1000            /* вимога ДЗ: не рідше 1 разу на секунду */

/* Біти сповіщень для головної задачі */
#define EVT_RTC         (1u << 0)
#define EVT_BME         (1u << 1)

/* Верхня частина екрана: група "текст + кільце" по центру по горизонталі.
 * TEXT_W - типова ширина часу шрифтом montserrat_20 (від 53 до 90 px) */
#define TEXT_W          80
#define TEXT_RING_GAP   8               /* відстань між текстом і кільцем, px */
#define GROUP_W         (TEXT_W + TEXT_RING_GAP + RING_D)
#define GROUP_X         ((OLED_W - GROUP_W) / 2)
#define TEXT_CX         (GROUP_X + TEXT_W / 2)          /* вісь часу і дати */

/* Кільце з 6 сегментів: кожен сегмент = 10 секунд */
#define RING_SEGMENTS   6
#define RING_D          32              /* зовнішній діаметр, px */
#define RING_CX         (GROUP_X + TEXT_W + TEXT_RING_GAP + RING_D / 2)
#define RING_CY         17              /* кільце займає рядки 1..33 */
#define RING_W          5               /* товщина сегмента, що горить, px */
#define RING_TRACK_W    1               /* товщина контуру сегмента, що не горить, px */
#define RING_GAP_DEG    16              /* проміжок між сегментами, градуси */

/* Текст: висота рядків шрифтів montserrat_20 і montserrat_10 */
#define TIME_LINE_H     22
#define DATE_LINE_H     11
#define TEXT_GAP        1               /* відстань між часом і датою, px */
#define TIME_Y          1
#define DATE_Y          (TIME_Y + TIME_LINE_H + TEXT_GAP)

/* Нижня частина екрана: два рядки montserrat_10 з даними BME280
 *   рядок 1: "T: 23.4°C"   "RH: 45%"
 *   рядок 2:      "P: 1013 hPa"           */
#define SENS_ROW1_Y     40
#define SENS_ROW2_Y     (SENS_ROW1_Y + DATE_LINE_H + 1)     /* 52..62 */

/* ---------- Глобальні дескриптори ---------- */
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_rtc;
static i2c_master_dev_handle_t s_bme;
static TaskHandle_t s_main_task;
static lv_obj_t *s_lbl_time;
static lv_obj_t *s_lbl_date;
static lv_obj_t *s_ring[RING_SEGMENTS];
static lv_obj_t *s_lbl_t;
static lv_obj_t *s_lbl_rh;
static lv_obj_t *s_lbl_p;

/* ---------- BCD ---------- */
static inline uint8_t bcd2bin(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static inline uint8_t bin2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

/* ====================================================================
 *  I2C шина
 * ==================================================================== */
static void i2c_bus_init(void)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_PORT,
        .sda_io_num = PIN_SDA,
        .scl_io_num = PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&cfg, &s_bus));
}

/* ====================================================================
 *  DS1307
 * ==================================================================== */
static esp_err_t rtc_write_time(const struct tm *t)
{
    uint8_t buf[8] = {
        DS1307_REG_SEC,
        bin2bcd(t->tm_sec) & 0x7F,              /* CH = 0 -> годинник іде */
        bin2bcd(t->tm_min),
        bin2bcd(t->tm_hour),                    /* 24-годинний режим */
        bin2bcd(t->tm_wday + 1),                /* 1..7 */
        bin2bcd(t->tm_mday),
        bin2bcd(t->tm_mon + 1),
        bin2bcd(t->tm_year - 100),              /* 2000..2099 */
    };
    return i2c_master_transmit(s_rtc, buf, sizeof(buf), 100);
}

/* Зчитування часу. Повертає ESP_ERR_INVALID_STATE, якщо годинник зупинений (CH=1) */
static esp_err_t rtc_read_time(struct tm *t)
{
    uint8_t reg = DS1307_REG_SEC;
    uint8_t d[7];

    esp_err_t err = i2c_master_transmit(s_rtc, &reg, 1, 200);
    if (err != ESP_OK) return err;

    err = i2c_master_receive(s_rtc, d, sizeof(d), 200);
    if (err != ESP_OK) return err;

    if (d[0] & 0x80) return ESP_ERR_INVALID_STATE;

    memset(t, 0, sizeof(*t));
    t->tm_sec  = bcd2bin(d[0] & 0x7F);
    t->tm_min  = bcd2bin(d[1] & 0x7F);
    t->tm_hour = bcd2bin(d[2] & 0x3F);
    t->tm_mday = bcd2bin(d[4] & 0x3F);
    t->tm_mon  = bcd2bin(d[5] & 0x1F) - 1;
    t->tm_year = bcd2bin(d[6]) + 100;

    /* День тижня обчислюємо самі (регістр DS1307 може бути невірним) */
    struct tm tmp = *t;
    tmp.tm_isdst = -1;
    mktime(&tmp);
    t->tm_wday = tmp.tm_wday;
    t->tm_yday = tmp.tm_yday;
    return ESP_OK;
}

/* Встановлення часу компіляції (використовується, якщо годинник зупинений) */
static void rtc_set_from_build_time(void)
{
    static const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int d, y, hh, mm, ss;
    sscanf(__DATE__, "%3s %d %d", mon, &d, &y);
    sscanf(__TIME__, "%d:%d:%d", &hh, &mm, &ss);

    struct tm t = {
        .tm_sec = ss, .tm_min = mm, .tm_hour = hh,
        .tm_mday = d, .tm_mon = (strstr(months, mon) - months) / 3,
        .tm_year = y - 1900, .tm_isdst = -1,
    };
    mktime(&t);                                  /* заповнює tm_wday */
    ESP_ERROR_CHECK(rtc_write_time(&t));
    ESP_LOGW(TAG, "RTC був зупинений -> встановлено час збірки: %s %s", __DATE__, __TIME__);
}

static void rtc_init(void)
{
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = DS1307_ADDR,
        .scl_speed_hz = I2C_FREQ_HZ,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_bus, &dev, &s_rtc));

    struct tm t;
    esp_err_t err = rtc_read_time(&t);
    if (err == ESP_ERR_INVALID_STATE) {
        rtc_set_from_build_time();
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "DS1307 не відповідає: %s", esp_err_to_name(err));
    }
}

/* ====================================================================
 *  BME280 (I2C)
 *  Запис: [адреса регістра, значення]. Читання: запис адреси регістра,
 *  потім repeated start і пакетне читання (адреса зростає автоматично).
 * ==================================================================== */
#define BME_REG_CALIB_TP    0x88    /* 0x88..0xA1: T1..T3, P1..P9, H1 */
#define BME_REG_ID          0xD0
#define BME_REG_CALIB_H     0xE1    /* 0xE1..0xE7: H2..H6 */
#define BME_REG_CTRL_HUM    0xF2
#define BME_REG_CTRL_MEAS   0xF4
#define BME_REG_CONFIG      0xF5
#define BME_REG_DATA        0xF7    /* 0xF7..0xFE: press[3], temp[3], hum[2] */

#define BME_CHIP_ID         0x60
#define BMP_CHIP_ID         0x58    /* BMP280: той самий датчик без вологості */

/* Налаштування вимірювань */
#define BME_CTRL_HUM_VAL    0x01                             /* osrs_h = x1 */
#define BME_CONFIG_VAL      ((0x2 << 5) | (0x2 << 2))        /* t_sb = 125 мс, IIR filter = 4 */
#define BME_CTRL_MEAS_SLEEP 0x00                             /* sleep mode */
#define BME_CTRL_MEAS_VAL   ((0x2 << 5) | (0x5 << 2) | 0x3)  /* osrs_t x2, osrs_p x16, normal mode */

#define BME_ADC_SKIPPED_20  0x80000 /* значення АЦП, якщо вимірювання ще не було */
#define BME_ADC_SKIPPED_16  0x8000

typedef struct {
    int32_t  temp_x100;   /* температура в сотих °C (2315 = 23,15 °C) */
    uint32_t hum_x100;    /* вологість у сотих % (4560 = 45,60 %) */
    uint32_t press_pa;    /* тиск у Па (101320 = 1013,20 гПа) */
} bme_data_t;

typedef struct {
    uint16_t T1; int16_t T2, T3;
    uint16_t P1; int16_t P2, P3, P4, P5, P6, P7, P8, P9;
    uint8_t  H1; int16_t H2; uint8_t H3; int16_t H4, H5; int8_t H6;
} bme_calib_t;

static bme_calib_t s_cal;
static bool s_bme_has_hum;
static bool s_bme_ready;

static inline uint16_t u16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline int16_t  s16le(const uint8_t *p) { return (int16_t)u16le(p); }

/* Пакетне читання len байт, починаючи з регістра reg */
static esp_err_t bme_read(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_bme, &reg, 1, buf, len, 100);
}

static esp_err_t bme_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_bme, buf, sizeof(buf), 100);
}

static esp_err_t bme_read_calibration(void)
{
    uint8_t b[26];
    esp_err_t err = bme_read(BME_REG_CALIB_TP, b, sizeof(b));
    if (err != ESP_OK) return err;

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
    s_cal.H1 = b[25];                 /* 0xA1 (0xA0 - резерв) */

    if (!s_bme_has_hum) return ESP_OK;

    uint8_t h[7];
    err = bme_read(BME_REG_CALIB_H, h, sizeof(h));
    if (err != ESP_OK) return err;

    s_cal.H2 = s16le(&h[0]);                                         /* 0xE1, 0xE2 */
    s_cal.H3 = h[2];                                                 /* 0xE3 */
    s_cal.H4 = (int16_t)(((int8_t)h[3] * 16) | (h[4] & 0x0F));       /* 0xE4[11:4], 0xE5[3:0] */
    s_cal.H5 = (int16_t)(((int8_t)h[5] * 16) | (h[4] >> 4));         /* 0xE6[11:4], 0xE5[7:4] */
    s_cal.H6 = (int8_t)h[6];                                         /* 0xE7 */
    return ESP_OK;
}

/* Налаштування датчика. Без затримок: калібрування копіюється з NVM
 * за ~2 мс після ввімкнення живлення, а перше вимірювання прочитає таймер. */
static esp_err_t bme_configure(void)
{
    s_bme_ready = false;

    uint8_t id = 0;
    esp_err_t err = bme_read(BME_REG_ID, &id, 1);
    if (err != ESP_OK) return err;

    if (id == BME_CHIP_ID) {
        s_bme_has_hum = true;
    } else if (id == BMP_CHIP_ID) {
        s_bme_has_hum = false;
        ESP_LOGW(TAG, "Це BMP280 (ID 0x58): датчик не вимірює вологість");
    } else {
        ESP_LOGE(TAG, "Невідомий ID чипа: 0x%02X", id);
        return ESP_ERR_NOT_FOUND;
    }

    err = bme_read_calibration();
    if (err != ESP_OK) return err;

    /* Регістр config приймає запис тільки в sleep mode.
     * ctrl_hum діє тільки після запису ctrl_meas, тому ctrl_meas - останній. */
    if ((err = bme_write(BME_REG_CTRL_MEAS, BME_CTRL_MEAS_SLEEP)) != ESP_OK) return err;
    if (s_bme_has_hum && (err = bme_write(BME_REG_CTRL_HUM, BME_CTRL_HUM_VAL)) != ESP_OK) return err;
    if ((err = bme_write(BME_REG_CONFIG, BME_CONFIG_VAL)) != ESP_OK) return err;
    if ((err = bme_write(BME_REG_CTRL_MEAS, BME_CTRL_MEAS_VAL)) != ESP_OK) return err;

    s_bme_ready = true;
    ESP_LOGI(TAG, "%s готовий", s_bme_has_hum ? "BME280" : "BMP280");
    return ESP_OK;
}

static void bme_init(void)
{
    /* Адреса залежить від SDO: шукаємо датчик на 0x76, потім на 0x77 */
    uint8_t addr = BME280_ADDR_LOW;
    if (i2c_master_probe(s_bus, addr, 50) != ESP_OK) {
        addr = BME280_ADDR_HIGH;
    }

    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = I2C_FREQ_HZ,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_bus, &dev, &s_bme));

    esp_err_t err = bme_configure();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BME280 (0x%02X) не відповідає: %s (повторна спроба в таймері)",
                 addr, esp_err_to_name(err));
    }
}

/* ---------- компенсація (datasheet BME280, розділ 4.2.3) ---------- */

/* Повертає температуру в сотих °C, t_fine потрібен для тиску і вологості */
static int32_t bme_compensate_t(int32_t adc_T, int32_t *t_fine)
{
    int32_t var1 = ((((adc_T >> 3) - ((int32_t)s_cal.T1 << 1))) * ((int32_t)s_cal.T2)) >> 11;
    int32_t var2 = (((((adc_T >> 4) - ((int32_t)s_cal.T1)) *
                      ((adc_T >> 4) - ((int32_t)s_cal.T1))) >> 12) * ((int32_t)s_cal.T3)) >> 14;
    *t_fine = var1 + var2;
    return (*t_fine * 5 + 128) >> 8;
}

/* Повертає тиск у Па у форматі Q24.8 (значення / 256 = Па) */
static uint32_t bme_compensate_p(int32_t adc_P, int32_t t_fine)
{
    int64_t var1 = (int64_t)t_fine - 128000;
    int64_t var2 = var1 * var1 * (int64_t)s_cal.P6;
    var2 = var2 + ((var1 * (int64_t)s_cal.P5) << 17);
    var2 = var2 + (((int64_t)s_cal.P4) << 35);
    var1 = ((var1 * var1 * (int64_t)s_cal.P3) >> 8) + ((var1 * (int64_t)s_cal.P2) << 12);
    var1 = (((((int64_t)1) << 47) + var1)) * ((int64_t)s_cal.P1) >> 33;
    if (var1 == 0) return 0;   /* захист від ділення на нуль */

    int64_t p = 1048576 - adc_P;
    p = (((p << 31) - var2) * 3125) / var1;
    var1 = (((int64_t)s_cal.P9) * (p >> 13) * (p >> 13)) >> 25;
    var2 = (((int64_t)s_cal.P8) * p) >> 19;
    p = ((p + var1 + var2) >> 8) + (((int64_t)s_cal.P7) << 4);
    return (uint32_t)p;
}

/* Повертає вологість у % у форматі Q22.10 (значення / 1024 = %) */
static uint32_t bme_compensate_h(int32_t adc_H, int32_t t_fine)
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

/* Читає останні виміри (normal mode - датчик міряє сам) і робить компенсацію */
static esp_err_t bme_read_data(bme_data_t *out)
{
    if (!s_bme_ready) {
        esp_err_t err = bme_configure();     /* відновлення після помилки */
        if (err != ESP_OK) return err;
    }

    /* Пакетне читання гарантує, що всі значення з одного вимірювання */
    uint8_t d[8] = {0};
    esp_err_t err = bme_read(BME_REG_DATA, d, s_bme_has_hum ? 8 : 6);
    if (err != ESP_OK) return err;

    int32_t adc_P = (int32_t)((d[0] << 12) | (d[1] << 4) | (d[2] >> 4));
    int32_t adc_T = (int32_t)((d[3] << 12) | (d[4] << 4) | (d[5] >> 4));
    int32_t adc_H = (int32_t)((d[6] << 8) | d[7]);

    /* Датчик міг перезапуститися (втрата живлення) і перейти в sleep mode */
    if (adc_T == BME_ADC_SKIPPED_20 || adc_P == BME_ADC_SKIPPED_20 ||
        (s_bme_has_hum && adc_H == BME_ADC_SKIPPED_16)) {
        s_bme_ready = false;
        return ESP_ERR_INVALID_RESPONSE;
    }

    int32_t t_fine;
    out->temp_x100 = bme_compensate_t(adc_T, &t_fine);
    out->press_pa  = (bme_compensate_p(adc_P, t_fine) + 128) >> 8;
    out->hum_x100  = s_bme_has_hum ? (bme_compensate_h(adc_H, t_fine) * 100 + 512) >> 10 : 0;
    return ESP_OK;
}

/* ====================================================================
 *  Дисплей SSD1306 (esp_lcd + LVGL)
 * ==================================================================== */
static lv_obj_t *small_label(lv_obj_t *scr, const char *text, int cx, int y)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_label_set_text(l, text);
    lv_obj_align(l, LV_ALIGN_TOP_MID, cx - OLED_W / 2, y);   /* центр по осі cx */
    return l;
}

static void display_init(void)
{
    /* 1. Панель I2C IO */
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_i2c_config_t io_cfg = {
        .dev_addr = OLED_ADDR,
        .scl_speed_hz = I2C_FREQ_HZ,
        .control_phase_bytes = 1,
        .dc_bit_offset = 6,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(s_bus, &io_cfg, &io));

    /* 2. Драйвер SSD1306 */
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_ssd1306_config_t ssd_cfg = { .height = OLED_H };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .bits_per_pixel = 1,
        .reset_gpio_num = GPIO_NUM_NC,
        .vendor_config = &ssd_cfg,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(io, &panel_cfg, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));

    /* 3. LVGL */
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io,
        .panel_handle = panel,
        .buffer_size = OLED_W * OLED_H,
        .double_buffer = true,
        .hres = OLED_W,
        .vres = OLED_H,
        .monochrome = true,
        /* Поворот на 180°: дзеркало по X і по Y робить контролер SSD1306.
         * lvgl_port_add_disp() сам надсилає ці налаштування на панель, тому
         * окремий виклик esp_lcd_panel_mirror() до нього не діє. */
        .rotation = { .swap_xy = false, .mirror_x = true, .mirror_y = true },
    };
    lv_disp_t *disp = lvgl_port_add_disp(&disp_cfg);
    ESP_ERROR_CHECK(disp ? ESP_OK : ESP_FAIL);

    /* 4. Інтерфейс: зверху час, дата і кільце, знизу дані BME280 */
    lvgl_port_lock(0);
    lv_obj_t *scr = lv_disp_get_scr_act(disp);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    /* Час і дата: центровані по осі TEXT_CX.
     * Ширина написів - за вмістом, LVGL перераховує позицію при зміні тексту. */
    s_lbl_time = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_time, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_lbl_time, lv_color_white(), 0);
    lv_label_set_text(s_lbl_time, "--:--:--");
    lv_obj_align(s_lbl_time, LV_ALIGN_TOP_MID, TEXT_CX - OLED_W / 2, TIME_Y);

    s_lbl_date = small_label(scr, "--- --.--.----", TEXT_CX, DATE_Y);

    /* Кільце з 6 дуг. Кут LVGL: 0° = праворуч, зростає за годинниковою стрілкою.
     * Сегмент 0 починається зверху (270°), далі за годинниковою стрілкою. */
    const int seg = 360 / RING_SEGMENTS;
    for (int i = 0; i < RING_SEGMENTS; i++) {
        uint16_t start = (270 + i * seg + RING_GAP_DEG / 2) % 360;
        uint16_t end   = (start + seg - RING_GAP_DEG) % 360;

        lv_obj_t *a = lv_arc_create(scr);
        lv_obj_remove_style_all(a);                       /* без теми, без ручки */
        lv_obj_clear_flag(a, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(a, RING_D, RING_D);
        lv_obj_set_pos(a, RING_CX - RING_D / 2, RING_CY - RING_D / 2);

        /* Фон: тонка лінія, щоб було видно весь контур кільця */
        lv_obj_set_style_arc_width(a, RING_TRACK_W, LV_PART_MAIN);
        lv_obj_set_style_arc_color(a, lv_color_white(), LV_PART_MAIN);
        lv_obj_set_style_arc_opa(a, LV_OPA_COVER, LV_PART_MAIN);

        /* Індикатор: товстий сегмент, видимий тільки коли горить */
        lv_obj_set_style_arc_width(a, RING_W, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(a, lv_color_white(), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(a, LV_OPA_TRANSP, LV_PART_INDICATOR);

        lv_arc_set_bg_angles(a, start, end);
        lv_arc_set_angles(a, start, end);
        s_ring[i] = a;
    }

    /* Роздільна лінія між годинником і даними датчика */
    static lv_point_t sep_pts[] = { { 0, 0 }, { OLED_W - 1, 0 } };
    lv_obj_t *sep = lv_line_create(scr);
    lv_line_set_points(sep, sep_pts, 2);
    lv_obj_set_style_line_width(sep, 1, 0);
    lv_obj_set_style_line_color(sep, lv_color_white(), 0);
    lv_obj_set_pos(sep, 0, SENS_ROW1_Y - 3);

    /* Три поля BME280: T і RH у лівій і правій половині, P по центру */
    s_lbl_t  = small_label(scr, "T: --.-\xC2\xB0" "C", OLED_W / 4,     SENS_ROW1_Y);
    s_lbl_rh = small_label(scr, "RH: --%",          OLED_W * 3 / 4, SENS_ROW1_Y);
    s_lbl_p  = small_label(scr, "P: ---- hPa",      OLED_W / 2,     SENS_ROW2_Y);
    lvgl_port_unlock();
}

static void display_update_time(const struct tm *t)
{
    char time_str[16];
    char date_str[24];
    strftime(time_str, sizeof(time_str), "%H:%M:%S", t);       /* 15:33:59 */
    strftime(date_str, sizeof(date_str), "%a %d.%m.%Y", t);    /* Sat 14.02.2026 */

    /* Сегмент i загоряється на секунді i*10 і горить до кінця хвилини */
    int lit = t->tm_sec / 10;                                  /* 0..5 */

    if (lvgl_port_lock(100)) {
        lv_label_set_text(s_lbl_time, time_str);
        lv_label_set_text(s_lbl_date, date_str);
        for (int i = 0; i < RING_SEGMENTS; i++) {
            lv_obj_set_style_arc_opa(s_ring[i], i <= lit ? LV_OPA_COVER : LV_OPA_TRANSP,
                                     LV_PART_INDICATOR);
        }
        lvgl_port_unlock();
    }
}

/* d == NULL -> датчик не відповідає, показуємо прочерки */
static void display_update_sensor(const bme_data_t *d)
{
    char t_str[24];
    char rh_str[24];
    char p_str[24];

    if (d) {
        snprintf(t_str, sizeof(t_str), "T: %.1f\xC2\xB0" "C", d->temp_x100 / 100.0f);
        if (s_bme_has_hum) {
            snprintf(rh_str, sizeof(rh_str), "RH: %u%%", (unsigned)((d->hum_x100 + 50) / 100));
        } else {
            snprintf(rh_str, sizeof(rh_str), "RH: n/a");
        }
        snprintf(p_str, sizeof(p_str), "P: %u hPa", (unsigned)((d->press_pa + 50) / 100));
    } else {
        snprintf(t_str, sizeof(t_str), "T: --.-\xC2\xB0" "C");
        snprintf(rh_str, sizeof(rh_str), "RH: --%%");
        snprintf(p_str, sizeof(p_str), "P: ---- hPa");
    }

    if (lvgl_port_lock(100)) {
        lv_label_set_text(s_lbl_t, t_str);
        lv_label_set_text(s_lbl_rh, rh_str);
        lv_label_set_text(s_lbl_p, p_str);
        lvgl_port_unlock();
    }
}

static void i2c_scan(void)
{
    for (uint8_t a = 0x08; a < 0x78; a++) {
        if (i2c_master_probe(s_bus, a, 50) == ESP_OK) {
            ESP_LOGI(TAG, "Знайдено пристрій: 0x%02X", a);
        }
    }
}

/* ====================================================================
 *  Таймери: callback тільки ставить біт події, роботу робить головна задача
 *  (у callback esp_timer не можна довго блокувати шину I2C)
 * ==================================================================== */
static void timer_cb(void *arg)
{
    xTaskNotify(s_main_task, (uint32_t)(uintptr_t)arg, eSetBits);
}

static void start_periodic_timer(const char *name, uint32_t evt, uint32_t period_ms)
{
    const esp_timer_create_args_t args = {
        .callback = timer_cb,
        .arg = (void *)(uintptr_t)evt,
        .name = name,
    };
    esp_timer_handle_t tmr;
    ESP_ERROR_CHECK(esp_timer_create(&args, &tmr));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tmr, (uint64_t)period_ms * 1000));
}

/* ====================================================================
 *  main
 * ==================================================================== */
void app_main(void)
{
    s_main_task = xTaskGetCurrentTaskHandle();

    i2c_bus_init();
    i2c_scan();
    rtc_init();
    bme_init();
    display_init();

    start_periodic_timer("rtc", EVT_RTC, RTC_PERIOD_MS);
    start_periodic_timer("bme", EVT_BME, BME_PERIOD_MS);

    /* Перше читання BME280 одразу, не чекаючи першого тіку таймера */
    xTaskNotify(s_main_task, EVT_BME, eSetBits);

    struct tm now, last = { .tm_sec = -1 };
    int64_t bme_last_us = 0;
    while (1) {
        /* Задача спить до події таймера: без vTaskDelay() */
        uint32_t evt = 0;
        xTaskNotifyWait(0, UINT32_MAX, &evt, portMAX_DELAY);

        if (evt & EVT_RTC) {
            esp_err_t err = rtc_read_time(&now);
            if (err == ESP_OK) {
                if (now.tm_sec != last.tm_sec) {     /* оновлюємо рівно при зміні секунди */
                    display_update_time(&now);
                    last = now;
                }
            } else {
                ESP_LOGE(TAG, "Помилка читання RTC: %s", esp_err_to_name(err));
            }
        }

        if (evt & EVT_BME) {
            bme_data_t d;
            esp_err_t err = bme_read_data(&d);
            if (err == ESP_OK) {
                display_update_sensor(&d);
                int64_t now_us = esp_timer_get_time();          /* мітка часу для логу */
                ESP_LOGI(TAG, "T=%.2f °C  RH=%.2f %%  P=%.2f hPa  (інтервал %lld мс)",
                         d.temp_x100 / 100.0f, d.hum_x100 / 100.0f, d.press_pa / 100.0f,
                         bme_last_us ? (now_us - bme_last_us) / 1000 : 0);
                bme_last_us = now_us;
            } else if (err == ESP_ERR_INVALID_RESPONSE) {
                /* Ще немає вимірювання (старт або перезапуск датчика) */
                ESP_LOGW(TAG, "BME280: даних ще немає");
            } else {
                display_update_sensor(NULL);
                ESP_LOGE(TAG, "Помилка читання BME280: %s", esp_err_to_name(err));
            }
        }
    }
}
