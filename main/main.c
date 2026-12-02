// Метеостанція-логер на ESP32-S3.
// BME280 вимірює T, H, P. DS1307 дає час. SSD1306 показує дані і меню.
// Енкодер керує меню. Записи зберігаються в кільцевому буфері в RAM.
// Команди UART: HELP, GET, SET, DUMP, CLEAR.
//
// Програма має один головний цикл і не створює задач. Цикл кожні LOOP_MS опитує
// датчики, енкодер і UART без очікування. Інтерфейс і команда DUMP - автомати станів.

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "i2c_bus.h"
#include "ssd1306.h"
#include "ds1307.h"
#include "bme280.h"
#include "encoder.h"
#include "history.h"
#include "uart_cmd.h"

static const char *TAG = "app";

/* ================= Апаратна частина ================= */

#define I2C_PORT          I2C_NUM_0
#define PIN_SDA           GPIO_NUM_8
#define PIN_SCL           GPIO_NUM_9
#define I2C_FAST_HZ       400000        // SSD1306 і BME280
#define RTC_SCL_HZ        DS1307_MAX_SCL_HZ  // DS1307 підтримує тільки 100 кГц

#define OLED_ADDR         0x3C
#define BME_ADDR          BME280_ADDR_LOW    // 0x76

#define ENC_PIN_A         GPIO_NUM_4    // CLK
#define ENC_PIN_B         GPIO_NUM_5    // DT
#define ENC_PIN_SW        GPIO_NUM_6    // кнопка
#define ENC_EDGES         4             // 2, якщо один клік дає пів циклу сигналу

#define CMD_UART          UART_NUM_0    // UART консолі (USB-UART міст на платі)
#define CMD_BAUD          115200

/* ================= Час роботи циклу ================= */

#define LOOP_MS           10            // період головного циклу
#define SENSE_MS         250           // період читання RTC і датчика
#define RETRY_MS          5000          // повторна ініціалізація датчика або дисплея після помилки
#define IDLE_TIMEOUT_MS   (CONFIG_APP_IDLE_TIMEOUT_S * 1000)

/* Набір інтервалів запису: 1 с ... 1 год */
static const uint32_t INTERVALS_S[] = {1, 2, 5, 10, 30, 60, 300, 600, 1800, 3600};
#define INTERVAL_COUNT    (int)(sizeof(INTERVALS_S) / sizeof(INTERVALS_S[0]))
#define DEFAULT_INTERVAL  3             // 10 с

/* ================= Стан застосунку ================= */

typedef enum { RTC_OK, RTC_ERROR, RTC_STOPPED } rtc_status_t;

/* Стан застосунку. Читає і змінює тільки головний цикл.
 *
 * Час застосунку (time) за замовчуванням дорівнює показам RTC.
 * Час, який вводить користувач (меню SET TIME або команда SET), змінює тільки час
 * застосунку і не записується в DS1307. Після цього час застосунку рахує esp_timer
 * від введеного значення, тому він іде, навіть якщо RTC зупинений або не відповідає.
 * Після перезапуску час застосунку знову береться з RTC. */
typedef struct {
    rtc_status_t  rtc;
    ds1307_time_t rtc_time;      // останні покази DS1307
    bool          time_valid;    // час застосунку відомий
    bool          manual;        // час застосунку задав користувач
    uint32_t      manual_unix;   // введений час (Unix)
    int64_t       manual_ms;     // момент введення за esp_timer, мс
    ds1307_time_t time;          // час застосунку
    bool          sensor_ok;
    bme280_data_t meas;
    int           interval_idx;
} app_state_t;

static app_state_t s_st = { .rtc = RTC_ERROR, .interval_idx = DEFAULT_INTERVAL };

/* Автомат станів команди DUMP. Вивід іде частинами, щоб цикл не зупинявся на секунди. */
typedef enum { DUMP_IDLE, DUMP_RUN } dump_mode_t;

#define DUMP_ROW_MAX  64        // найдовший рядок CSV з запасом, байт

static struct {
    dump_mode_t mode;
    record_t   *buf;            // копія історії на момент команди
    size_t      count;
    size_t      next;           // номер наступного рядка
} s_dump;

/* Автомат станів інтерфейсу */
typedef enum { UI_BROWSE, UI_HIST, UI_INTERVAL, UI_TIME, UI_CLEAR } ui_mode_t;

typedef enum { MENU_MAIN, MENU_HISTORY, MENU_INTERVAL, MENU_SET_TIME, MENU_CLEAR, MENU_COUNT } menu_item_t;
static const char *const MENU_NAMES[MENU_COUNT] = {"MAIN", "HISTORY", "INTERVAL", "SET TIME", "CLEAR LOG"};

#define TIME_FIELDS 6
static const char *const TIME_FIELD_NAMES[TIME_FIELDS] = {"YEAR", "MONTH", "DAY", "HOUR", "MIN", "SEC"};

/* Стан інтерфейсу */
static struct {
    ui_mode_t     mode;
    int           menu;         // menu_item_t у режимі UI_BROWSE
    int           hist_pos;     // 0 = найновіший запис
    int           interval_sel;
    int           time_field;   // 0..5: рік, місяць, день, години, хвилини, секунди
    ds1307_time_t time_edit;
    bool          clear_yes;
} s_ui;

static bool s_display_ok;
static bool s_sensor_ready;

/* ================= Форматування ================= */

static void fmt_datetime(char *buf, size_t n, const ds1307_time_t *t)
{
    snprintf(buf, n, "%04u-%02u-%02u %02u:%02u:%02u",
             t->year, t->month, t->day, t->hour, t->min, t->sec);
}

/* Число з фіксованою комою: value / 10^decimals, наприклад -5 -> "-0.05" */
static void fmt_fixed(char *buf, size_t n, int32_t value, int decimals)
{
    int32_t div = decimals == 2 ? 100 : 10;
    const char *sign = value < 0 ? "-" : "";
    uint32_t a = value < 0 ? (uint32_t)(-value) : (uint32_t)value;
    snprintf(buf, n, "%s%" PRIu32 ".%0*" PRIu32, sign, a / div, decimals, a % div);
}

static void fmt_interval(char *buf, size_t n, uint32_t s)
{
    if (s >= 3600 && s % 3600 == 0) {
        snprintf(buf, n, "%" PRIu32 " h", s / 3600);
    } else if (s >= 60 && s % 60 == 0) {
        snprintf(buf, n, "%" PRIu32 " min", s / 60);
    } else {
        snprintf(buf, n, "%" PRIu32 " s", s);
    }
}

static void fmt_timestamp(char *buf, size_t n, uint32_t ts)
{
    if (ts == 0) {
        snprintf(buf, n, "time unknown");
        return;
    }
    ds1307_time_t t;
    ds1307_from_unix(ts, &t);
    fmt_datetime(buf, n, &t);
}

/* ================= Час збірки (запуск RTC і початкове значення для SET TIME) ================= */

static ds1307_time_t build_time(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int d = 1, y = 2026, hh = 0, mm = 0, ss = 0;
    sscanf(__DATE__, "%3s %d %d", mon, &d, &y);
    sscanf(__TIME__, "%d:%d:%d", &hh, &mm, &ss);
    const char *p = strstr(months, mon);
    ds1307_time_t t = {
        .year = (uint16_t)y, .month = p ? (uint8_t)((p - months) / 3 + 1) : 1,
        .day = (uint8_t)d, .hour = (uint8_t)hh, .min = (uint8_t)mm, .sec = (uint8_t)ss,
    };
    return t;
}

/* Під час старту: якщо DS1307 зупинений (CH = 1) або має неправильні дані,
 * записує в нього час збірки і запускає генератор. Інших записів у DS1307 немає:
 * час, який вводить користувач, змінює тільки час застосунку. */
static void rtc_start_if_stopped(void)
{
    ds1307_time_t t;
    bool halted = false;
    esp_err_t err = ds1307_get_time(&t, &halted);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC ERROR: DS1307 не відповідає (%s)", esp_err_to_name(err));
        return;
    }
    if (!halted && ds1307_time_is_valid(&t)) {
        return;
    }

    char raw[24], bt[24];
    fmt_datetime(raw, sizeof(raw), &t);
    ds1307_time_t b = build_time();
    fmt_datetime(bt, sizeof(bt), &b);
    ESP_LOGW(TAG, "DS1307 %s (регістри: %s). Записую час збірки: %s",
             halted ? "зупинений, CH = 1" : "має неправильні дані", raw, bt);

    err = ds1307_set_time(&b);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Помилка запису в DS1307: %s", esp_err_to_name(err));
        return;
    }
    /* Перевірка: біт CH має стати 0 */
    err = ds1307_get_time(&t, &halted);
    if (err == ESP_OK && !halted) {
        ESP_LOGI(TAG, "DS1307 запущено");
    } else {
        ESP_LOGE(TAG, "DS1307 не запустився. Перевірте батарею або живлення модуля");
    }
}

/* ================= Вимірювання і запис ================= */

/* Обчислює час застосунку */
static void app_time_update(int64_t now_ms)
{
    if (s_st.manual) {
        uint32_t elapsed_s = (uint32_t)((now_ms - s_st.manual_ms) / 1000);
        ds1307_from_unix(s_st.manual_unix + elapsed_s, &s_st.time);
        s_st.time_valid = true;
    } else if (s_st.rtc == RTC_OK) {
        s_st.time = s_st.rtc_time;
        s_st.time_valid = true;
    } else {
        s_st.time = (ds1307_time_t){0};
        s_st.time_valid = false;
    }
}

/* Задає час застосунку. DS1307 не змінюється. Викликають меню і команда SET. */
static void app_set_time(const ds1307_time_t *t)
{
    s_st.manual = true;
    s_st.manual_unix = ds1307_to_unix(t);
    s_st.manual_ms = esp_timer_get_time() / 1000;
    app_time_update(s_st.manual_ms);     // GET одразу після SET бачить новий час
}

/* Читає RTC і датчик, оновлює спільний стан. Повертає true, якщо дані на екрані змінились. */
static bool sense(int64_t now_ms)
{
    static int64_t last_retry_ms = -RETRY_MS;

    ds1307_time_t t = {0};
    bool halted = false;
    esp_err_t err = ds1307_get_time(&t, &halted);
    const esp_err_t err_rtc = err;
    rtc_status_t rtc = err != ESP_OK ? RTC_ERROR
                     : (halted || !ds1307_time_is_valid(&t)) ? RTC_STOPPED : RTC_OK;

    if (!s_sensor_ready && now_ms - last_retry_ms >= RETRY_MS) {
        last_retry_ms = now_ms;
        s_sensor_ready = bme280_init(BME_ADDR, I2C_FAST_HZ) == ESP_OK;
    }
    bme280_data_t m = {0};
    bool sensor_ok = false;
    if (s_sensor_ready) {
        err = bme280_read(&m);
        sensor_ok = err == ESP_OK;
        if (!sensor_ok) {
            s_sensor_ready = false;      // наступна спроба - повна ініціалізація
            last_retry_ms = now_ms;
        }
    }

    app_state_t old = s_st;
    s_st.rtc = rtc;
    s_st.rtc_time = t;
    app_time_update(now_ms);
    s_st.sensor_ok = sensor_ok;
    if (sensor_ok) {
        s_st.meas = m;
    }
    const app_state_t cur = s_st;

    /* Логуємо тільки зміну стану, а не кожну помилку */
    if (rtc != old.rtc) {
        char raw[24];
        fmt_datetime(raw, sizeof(raw), &t);
        if (rtc == RTC_OK) {
            ESP_LOGI(TAG, "RTC працює: %s", raw);
        } else if (rtc == RTC_ERROR) {
            ESP_LOGW(TAG, "RTC ERROR: DS1307 не відповідає (%s)", esp_err_to_name(err_rtc));
        } else if (halted) {
            ESP_LOGW(TAG, "RTC STOPPED: біт CH = 1, генератор DS1307 зупинений (регістри: %s)", raw);
        } else {
            ESP_LOGW(TAG, "RTC STOPPED: неправильні дані в регістрах DS1307: %s", raw);
        }
    }
    if (sensor_ok != old.sensor_ok) {
        if (sensor_ok) {
            ESP_LOGI(TAG, "Датчик працює");
        } else {
            ESP_LOGW(TAG, "SENSOR ERROR: BME280 не відповідає");
        }
    }

    return rtc != old.rtc || sensor_ok != old.sensor_ok ||
           cur.time_valid != old.time_valid || cur.manual != old.manual ||
           memcmp(&cur.time, &old.time, sizeof(cur.time)) != 0 ||
           (sensor_ok && memcmp(&m, &old.meas, sizeof(m)) != 0);
}

static void log_record(void)
{
    if (!s_st.sensor_ok) {
        ESP_LOGW(TAG, "Запис пропущено: датчик не працює");
        return;
    }
    record_t r = {
        .timestamp = s_st.time_valid ? ds1307_to_unix(&s_st.time) : 0,
        .temp_x100 = (int16_t)s_st.meas.temp_x100,
        .hum_x100  = (uint16_t)s_st.meas.hum_x100,
        .press_x10 = (uint16_t)((s_st.meas.press_pa + 5) / 10),
    };
    bool overwrite = history_add(&r);

    char ts[24], tc[12], hc[12], pc[12];
    fmt_timestamp(ts, sizeof(ts), r.timestamp);
    fmt_fixed(tc, sizeof(tc), r.temp_x100, 2);
    fmt_fixed(hc, sizeof(hc), r.hum_x100, 2);
    fmt_fixed(pc, sizeof(pc), r.press_x10, 1);
    ESP_LOGI(TAG, "Запис %u/%u: %s  T=%s C  H=%s %%  P=%s hPa%s",
             (unsigned)history_count(), (unsigned)history_capacity(), ts, tc, hc, pc,
             overwrite ? "  (найстаріший запис замінено)" : "");
}

/* ================= Екрани ================= */

#define BAR_Y  55     // нижній рядок: інверсна смуга з текстом

static void draw_bar(const char *text)
{
    ssd1306_fill_rect(0, BAR_Y, SSD1306_WIDTH, SSD1306_HEIGHT - BAR_Y, true);
    ssd1306_text_center(BAR_Y + 1, text, 1, false);
}

/* Текст на білій смузі на всю ширину екрана (повідомлення про помилку) */
static void draw_alert(int y, const char *text)
{
    ssd1306_fill_rect(0, y - 1, SSD1306_WIDTH, SSD1306_FONT_H + 2, true);
    ssd1306_text_center(y, text, 1, false);
}

/* T великим шрифтом, H і P звичайним */
static void draw_measurements(int y_big, int y_h, int y_p, int32_t t_x100, uint32_t h_x100,
                              uint32_t p_x10, bool has_hum)
{
    char a[16], b[32];
    fmt_fixed(a, sizeof(a), t_x100, 2);
    snprintf(b, sizeof(b), "%s" SSD1306_DEGREE "C", a);
    ssd1306_text_center(y_big, b, 2, true);

    if (has_hum) {
        fmt_fixed(a, sizeof(a), (int32_t)h_x100, 2);
        snprintf(b, sizeof(b), "Hum   %s %%", a);
    } else {
        snprintf(b, sizeof(b), "Hum   --");
    }
    ssd1306_text(4, y_h, b, 1, true);

    fmt_fixed(a, sizeof(a), (int32_t)p_x10, 1);
    snprintf(b, sizeof(b), "Pres  %s hPa", a);
    ssd1306_text(4, y_p, b, 1, true);
}

static void draw_browse(const app_state_t *st)
{
    char buf[32];
    /* Якщо час задав користувач, а RTC не працює, рядок кожні 2 с
     * показує по черзі час застосунку і помилку RTC */
    bool show_time = st->time_valid && (st->rtc == RTC_OK || (st->time.sec / 2) % 2 == 0);
    if (show_time) {
        fmt_datetime(buf, sizeof(buf), &st->time);
        ssd1306_text_center(0, buf, 1, true);
    } else {
        draw_alert(1, st->rtc == RTC_ERROR ? "RTC ERROR" : "RTC STOPPED");
    }

    if (st->sensor_ok) {
        draw_measurements(11, 30, 39, st->meas.temp_x100, st->meas.hum_x100,
                          (st->meas.press_pa + 5) / 10, bme280_has_humidity());
    } else {
        draw_alert(19, "SENSOR ERROR");
        ssd1306_text(4, 30, "Hum   --", 1, true);
        ssd1306_text(4, 39, "Pres  --", 1, true);
    }

    char iv[12];
    fmt_interval(iv, sizeof(iv), INTERVALS_S[st->interval_idx]);
    snprintf(buf, sizeof(buf), "Rec %u  Int %s", (unsigned)history_count(), iv);
    ssd1306_text_center(47, buf, 1, true);

    snprintf(buf, sizeof(buf), "<  %s  >", MENU_NAMES[s_ui.menu]);
    draw_bar(buf);
}

static void draw_hist(void)
{
    char buf[32];
    int count = (int)history_count();
    if (s_ui.hist_pos >= count) {
        s_ui.hist_pos = count > 0 ? count - 1 : 0;
    }

    record_t r;
    if (count == 0 || !history_get_newest(s_ui.hist_pos, &r)) {
        ssd1306_text_center(0, "HISTORY", 1, true);
        ssd1306_text_center(24, "No records", 1, true);
    } else {
        snprintf(buf, sizeof(buf), "HISTORY %d/%d", s_ui.hist_pos + 1, count);
        ssd1306_text_center(0, buf, 1, true);
        fmt_timestamp(buf, sizeof(buf), r.timestamp);
        ssd1306_text_center(10, buf, 1, true);
        draw_measurements(21, 38, 47, r.temp_x100, r.hum_x100, r.press_x10,
                          bme280_has_humidity());
    }
    draw_bar("PRESS: BACK");
}

static void draw_interval(const app_state_t *st)
{
    char iv[12], buf[32];
    ssd1306_text_center(0, "LOG INTERVAL", 1, true);

    fmt_interval(iv, sizeof(iv), INTERVALS_S[s_ui.interval_sel]);
    snprintf(buf, sizeof(buf), "%s%s%s", s_ui.interval_sel > 0 ? "< " : "  ", iv,
             s_ui.interval_sel < INTERVAL_COUNT - 1 ? " >" : "  ");
    ssd1306_text_center(18, buf, 2, true);

    fmt_interval(iv, sizeof(iv), INTERVALS_S[st->interval_idx]);
    snprintf(buf, sizeof(buf), "now: %s", iv);
    ssd1306_text_center(42, buf, 1, true);
    draw_bar("PRESS: SAVE");
}

static void draw_time_edit(void)
{
    const ds1307_time_t *t = &s_ui.time_edit;
    char date[16], tim[16], buf[32];
    snprintf(date, sizeof(date), "%04u-%02u-%02u", t->year, t->month, t->day);
    snprintf(tim, sizeof(tim), "%02u:%02u:%02u", t->hour, t->min, t->sec);

    ssd1306_text_center(0, "SET TIME", 1, true);

    const int step = SSD1306_CHAR_W * 2;     // крок символу при scale = 2
    const int y_date = 13, y_time = 33;
    const int x_date = (SSD1306_WIDTH - ssd1306_text_width(date, 2)) / 2;
    const int x_time = (SSD1306_WIDTH - ssd1306_text_width(tim, 2)) / 2;
    ssd1306_text(x_date, y_date, date, 2, true);
    ssd1306_text(x_time, y_time, tim, 2, true);

    /* Поле, яке редагуємо: позиція першого символу і кількість символів */
    static const struct { int pos, len; } F[TIME_FIELDS] = {
        {0, 4}, {5, 2}, {8, 2}, {0, 2}, {3, 2}, {6, 2},
    };
    int f = s_ui.time_field;
    int x0 = (f < 3 ? x_date : x_time) + F[f].pos * step;
    int y0 = f < 3 ? y_date : y_time;
    ssd1306_invert_rect(x0 - 2, y0 - 2, F[f].len * step + 2, SSD1306_FONT_H * 2 + 4);

    snprintf(buf, sizeof(buf), "%s %d/%d: %s", TIME_FIELD_NAMES[f], f + 1, TIME_FIELDS,
             f == TIME_FIELDS - 1 ? "SAVE" : "NEXT");
    draw_bar(buf);
}

static void draw_clear(void)
{
    char buf[32];
    ssd1306_text_center(0, "CLEAR LOG?", 1, true);
    snprintf(buf, sizeof(buf), "%u records", (unsigned)history_count());
    ssd1306_text_center(13, buf, 1, true);

    const int y = 30;
    ssd1306_text(22, y, "NO", 2, true);
    ssd1306_text(72, y, "YES", 2, true);
    if (s_ui.clear_yes) {
        ssd1306_invert_rect(68, y - 3, ssd1306_text_width("YES", 2) + 8, SSD1306_FONT_H * 2 + 6);
    } else {
        ssd1306_invert_rect(18, y - 3, ssd1306_text_width("NO", 2) + 8, SSD1306_FONT_H * 2 + 6);
    }
    draw_bar("PRESS: OK");
}

static void redraw(void)
{
    if (!s_display_ok) {
        return;
    }
    ssd1306_clear();
    switch (s_ui.mode) {
    case UI_BROWSE:   draw_browse(&s_st);   break;
    case UI_HIST:     draw_hist();          break;
    case UI_INTERVAL: draw_interval(&s_st); break;
    case UI_TIME:     draw_time_edit();    break;
    case UI_CLEAR:    draw_clear();        break;
    }
    esp_err_t err = ssd1306_flush();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Дисплей не відповідає: %s", esp_err_to_name(err));
        s_display_ok = false;
    }
}

/* ================= Обробка подій енкодера ================= */

static int wrap(int v, int lo, int hi)
{
    if (v > hi) return lo;
    if (v < lo) return hi;
    return v;
}

static int clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void time_adjust(ds1307_time_t *t, int field, int d)
{
    switch (field) {
    case 0: t->year  = (uint16_t)wrap(t->year + d, 2000, 2099); break;
    case 1: t->month = (uint8_t)wrap(t->month + d, 1, 12); break;
    case 2: t->day   = (uint8_t)wrap(t->day + d, 1, ds1307_days_in_month(t->year, t->month)); break;
    case 3: t->hour  = (uint8_t)wrap(t->hour + d, 0, 23); break;
    case 4: t->min   = (uint8_t)wrap(t->min + d, 0, 59); break;
    case 5: t->sec   = (uint8_t)wrap(t->sec + d, 0, 59); break;
    }
    /* Після зміни року або місяця день може вийти за межі місяця */
    uint8_t dim = ds1307_days_in_month(t->year, t->month);
    if (t->day > dim) {
        t->day = dim;
    }
}

static void ui_back(void)
{
    s_ui.mode = UI_BROWSE;
}

static void ui_open(void)
{
    switch (s_ui.menu) {
    case MENU_MAIN:
        return;
    case MENU_HISTORY:
        s_ui.hist_pos = 0;
        s_ui.mode = UI_HIST;
        break;
    case MENU_INTERVAL:
        s_ui.interval_sel = s_st.interval_idx;
        s_ui.mode = UI_INTERVAL;
        break;
    case MENU_SET_TIME:
        s_ui.time_edit = s_st.time_valid ? s_st.time : build_time();
        if (!ds1307_time_is_valid(&s_ui.time_edit)) {
            s_ui.time_edit = (ds1307_time_t){ .year = 2026, .month = 1, .day = 1 };
        }
        s_ui.time_field = 0;
        s_ui.mode = UI_TIME;
        break;
    case MENU_CLEAR:
        s_ui.clear_yes = false;
        s_ui.mode = UI_CLEAR;
        break;
    }
    ESP_LOGI(TAG, "Відкрито %s", MENU_NAMES[s_ui.menu]);
}

static void set_interval(int idx, int64_t now_ms, int64_t *next_log_ms, int64_t last_log_ms)
{
    s_st.interval_idx = idx;

    /* Наступний запис - через новий інтервал від попереднього запису */
    *next_log_ms = last_log_ms + (int64_t)INTERVALS_S[idx] * 1000;
    if (*next_log_ms < now_ms) {
        *next_log_ms = now_ms;
    }
    char iv[12];
    fmt_interval(iv, sizeof(iv), INTERVALS_S[idx]);
    ESP_LOGI(TAG, "Інтервал запису: %s", iv);
}

static void ui_event(encoder_event_t ev, int64_t now_ms, int64_t *next_log_ms, int64_t last_log_ms)
{
    int d = ev == ENC_CW ? 1 : (ev == ENC_CCW ? -1 : 0);
    bool press = ev == ENC_PRESS;
    ESP_LOGD(TAG, "Подія енкодера: %s", encoder_event_name(ev));

    switch (s_ui.mode) {
    case UI_BROWSE:
        if (press) {
            ui_open();
        } else {
            s_ui.menu = wrap(s_ui.menu + d, 0, MENU_COUNT - 1);
        }
        break;

    case UI_HIST: {
        int count = (int)history_count();
        if (press) {
            ui_back();
        } else if (count > 0) {
            s_ui.hist_pos = clamp(s_ui.hist_pos + d, 0, count - 1);   // CW = старіші записи
        }
        break;
    }

    case UI_INTERVAL:
        if (press) {
            set_interval(s_ui.interval_sel, now_ms, next_log_ms, last_log_ms);
            ui_back();
        } else {
            s_ui.interval_sel = clamp(s_ui.interval_sel + d, 0, INTERVAL_COUNT - 1);
        }
        break;

    case UI_TIME:
        if (!press) {
            time_adjust(&s_ui.time_edit, s_ui.time_field, d);
        } else if (s_ui.time_field < TIME_FIELDS - 1) {
            s_ui.time_field++;
        } else {
            char buf[24];
            fmt_datetime(buf, sizeof(buf), &s_ui.time_edit);
            app_set_time(&s_ui.time_edit);
            ESP_LOGI(TAG, "Час застосунку (енкодер): %s. DS1307 не змінено", buf);
            ui_back();
        }
        break;

    case UI_CLEAR:
        if (!press) {
            s_ui.clear_yes = !s_ui.clear_yes;
        } else {
            if (s_ui.clear_yes) {
                history_clear();
                ESP_LOGI(TAG, "Історію очищено (енкодер)");
            }
            ui_back();
        }
        break;
    }
}

/* ================= Команди UART ================= */

static void cmd_get(void)
{
    const app_state_t *st = &s_st;
    char a[24], iv[12];

    if (st->time_valid) {
        fmt_datetime(a, sizeof(a), &st->time);
        printf("time: %s (%s)\n", a, st->manual ? "set by user" : "RTC");
    } else {
        printf("time: unknown\n");
    }
    if (st->rtc == RTC_OK) {
        fmt_datetime(a, sizeof(a), &st->rtc_time);
        printf("rtc: %s\n", a);
    } else {
        printf("rtc: %s\n", st->rtc == RTC_ERROR ? "RTC ERROR" : "RTC STOPPED");
    }
    if (st->sensor_ok) {
        fmt_fixed(a, sizeof(a), st->meas.temp_x100, 2);
        printf("T: %s C\n", a);
        if (bme280_has_humidity()) {
            fmt_fixed(a, sizeof(a), (int32_t)st->meas.hum_x100, 2);
            printf("H: %s %%\n", a);
        } else {
            printf("H: --\n");
        }
        fmt_fixed(a, sizeof(a), (int32_t)((st->meas.press_pa + 5) / 10), 1);
        printf("P: %s hPa\n", a);
    } else {
        printf("sensor: SENSOR ERROR\n");
    }
    fmt_interval(iv, sizeof(iv), INTERVALS_S[st->interval_idx]);
    printf("log: %u of %u records, interval %s\n",
           (unsigned)history_count(), (unsigned)history_capacity(), iv);
}

static void cmd_set(const uart_cmd_datetime_t *dt)
{
    ds1307_time_t t = {
        .year = (uint16_t)dt->year, .month = (uint8_t)dt->month, .day = (uint8_t)dt->day,
        .hour = (uint8_t)dt->hour, .min = (uint8_t)dt->min, .sec = (uint8_t)dt->sec,
    };
    if (dt->year < 2000 || dt->year > 2099 || dt->month < 1 || dt->month > 12 ||
        dt->day < 1 || dt->day > 31 || dt->hour < 0 || dt->hour > 23 ||
        dt->min < 0 || dt->min > 59 || dt->sec < 0 || dt->sec > 59 ||
        !ds1307_time_is_valid(&t)) {
        printf("ERROR: date or time out of range (years 2000..2099)\n");
        return;
    }
    app_set_time(&t);
    char buf[24];
    fmt_datetime(buf, sizeof(buf), &t);
    printf("OK: app time set to %s (RTC not changed)\n", buf);
    ESP_LOGI(TAG, "Час застосунку (UART): %s. DS1307 не змінено", buf);
}

/* DUMP_IDLE -> DUMP_RUN. 1000 записів - це приблизно 54 КБ, на 115200 бод вивід
 * триває ~5 с. Тому dump_step() виводить кілька рядків за один прохід циклу. */
static void dump_start(void)
{
    /* Копія історії: поки йде вивід, цикл може додати нові записи */
    size_t n = history_count();
    s_dump.buf = malloc((n ? n : 1) * sizeof(record_t));
    if (!s_dump.buf) {
        printf("ERROR: no memory\n");
        return;
    }
    s_dump.count = history_copy(s_dump.buf, n);
    s_dump.next = 0;
    s_dump.mode = DUMP_RUN;
    /* Інформаційні повідомлення не змішуються з рядками CSV */
    esp_log_level_set(TAG, ESP_LOG_WARN);
    printf("idx,timestamp,datetime,temp_C,hum_pct,press_hPa\n");
}

/* DUMP_RUN: виводить рядки, поки є місце в буфері передачі UART. Не чекає. */
static void dump_step(void)
{
    while (s_dump.next < s_dump.count && uart_cmd_tx_free() >= DUMP_ROW_MAX) {
        const record_t *r = &s_dump.buf[s_dump.next];
        char dt[24] = "", tc[12], hc[12], pc[12];
        if (r->timestamp) {
            fmt_timestamp(dt, sizeof(dt), r->timestamp);
        }
        fmt_fixed(tc, sizeof(tc), r->temp_x100, 2);
        fmt_fixed(hc, sizeof(hc), r->hum_x100, 2);
        fmt_fixed(pc, sizeof(pc), r->press_x10, 1);
        printf("%u,%" PRIu32 ",%s,%s,%s,%s\n", (unsigned)s_dump.next, r->timestamp, dt, tc, hc, pc);
        fflush(stdout);
        s_dump.next++;
    }
    if (s_dump.next < s_dump.count) {
        return;
    }
    /* DUMP_RUN -> DUMP_IDLE */
    free(s_dump.buf);
    s_dump.buf = NULL;
    s_dump.mode = DUMP_IDLE;
    esp_log_level_set(TAG, ESP_LOG_INFO);
    ESP_LOGI(TAG, "DUMP: %u записів", (unsigned)s_dump.count);
}

/* Виконує команду. Повертає true, якщо треба перемалювати екран. */
static bool on_command(const uart_cmd_t *cmd)
{
    bool changed = false;
    switch (cmd->type) {
    case UART_CMD_HELP:
        fputs(uart_cmd_help_text(), stdout);
        break;
    case UART_CMD_GET:
        cmd_get();
        break;
    case UART_CMD_SET:
        cmd_set(&cmd->dt);
        changed = true;
        break;
    case UART_CMD_DUMP:
        dump_start();
        break;
    case UART_CMD_CLEAR:
        history_clear();
        printf("OK: history cleared\n");
        ESP_LOGI(TAG, "Історію очищено (UART)");
        changed = true;
        break;
    case UART_CMD_INVALID:
        printf("ERROR: %s\n", cmd->error);
        break;
    }
    fflush(stdout);
    return changed;
}

/* ================= main ================= */

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

void app_main(void)
{
    /* 1. Шина I2C */
    ESP_ERROR_CHECK(i2c_bus_init(I2C_PORT, PIN_SDA, PIN_SCL));
    i2c_bus_scan();

    /* 2. Дисплей. Без дисплея логер працює далі. */
    s_display_ok = ssd1306_init(OLED_ADDR, I2C_FAST_HZ) == ESP_OK;

    /* 3. RTC і 4. датчик. Помилки показує екран, ініціалізацію повторює цикл. */
    ESP_ERROR_CHECK(ds1307_init(RTC_SCL_HZ));
    rtc_start_if_stopped();
    s_sensor_ready = bme280_init(BME_ADDR, I2C_FAST_HZ) == ESP_OK;

    /* 5. Історія */
    ESP_ERROR_CHECK(history_init(0));

    /* 6. Енкодер */
    const encoder_config_t enc_cfg = {
        .pin_a = ENC_PIN_A, .pin_b = ENC_PIN_B, .pin_sw = ENC_PIN_SW,
        .edges_per_detent = ENC_EDGES, .reverse = false,
    };
    ESP_ERROR_CHECK(encoder_init(&enc_cfg));

    /* 7. UART */
    ESP_ERROR_CHECK(uart_cmd_init(CMD_UART, CMD_BAUD));

    int64_t t = now_ms();
    int64_t last_sense_ms = t - SENSE_MS;
    int64_t last_display_retry_ms = t;
    int64_t next_log_ms = t + SENSE_MS;   // перший запис після першого читання
    int64_t last_log_ms = t;
    int64_t last_input_ms = t;
    bool dirty = true;

    /* Головний цикл. Кожен крок перевіряє свою умову і не чекає. */
    for (;;) {
        t = now_ms();

        /* 1. Зчитує RTC і датчик */
        if (t - last_sense_ms >= SENSE_MS) {
            last_sense_ms = t;
            dirty |= sense(t);
        }

        /* 2. Якщо минув інтервал запису, додає запис в історію */
        if (t >= next_log_ms) {
            /* Свіжі покази: інакше час запису відстає до SENSE_MS і крок між
             * мітками часу стає 9 або 11 с замість 10 с */
            dirty |= sense(t);
            last_sense_ms = t;
            log_record();
            last_log_ms = t;
            uint32_t iv = INTERVALS_S[s_st.interval_idx];
            next_log_ms += (int64_t)iv * 1000;
            if (next_log_ms <= t) {
                next_log_ms = t + (int64_t)iv * 1000;
            }
            dirty = true;
        }

        /* 3. Обробляє всі нові події енкодера */
        encoder_event_t ev;
        while (encoder_poll(&ev)) {
            t = now_ms();
            last_input_ms = t;
            ui_event(ev, t, &next_log_ms, last_log_ms);
            dirty = true;
        }

        /* 4. UART: поки йде DUMP, нові команди чекають у буфері драйвера */
        if (s_dump.mode == DUMP_RUN) {
            dump_step();
        } else {
            uart_cmd_t cmd;
            if (uart_cmd_poll(&cmd)) {
                dirty |= on_command(&cmd);
            }
        }

        /* 5. Таймаут бездіяльності: повертає на головний екран */
        t = now_ms();
        if ((s_ui.mode != UI_BROWSE || s_ui.menu != MENU_MAIN) &&
            t - last_input_ms >= IDLE_TIMEOUT_MS) {
            ESP_LOGI(TAG, "Таймаут %d с: головний екран", CONFIG_APP_IDLE_TIMEOUT_S);
            s_ui.mode = UI_BROWSE;
            s_ui.menu = MENU_MAIN;
            dirty = true;
        }

        /* 6. Дисплей міг втратити живлення: повторна ініціалізація */
        if (!s_display_ok && t - last_display_retry_ms >= RETRY_MS) {
            last_display_retry_ms = t;
            s_display_ok = ssd1306_init(OLED_ADDR, I2C_FAST_HZ) == ESP_OK;
            dirty |= s_display_ok;
        }

        /* 7. Перемальовує екран */
        if (dirty) {
            redraw();
            dirty = false;
        }

        /* Пауза дає час системним задачам ESP-IDF (інакше спрацює сторожовий таймер) */
        vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
    }
}
