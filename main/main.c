// Мініпроєкт «Мінітермостат»: PID-керування нагрівачем.
//
// Схема:
//   3V3 -- 10 кОм --+-- NTC 10 кОм (B = 3950) -- GND,  точка "+" -> GPIO4
//   GPIO5 -- 1 кОм -- база 2N2222A, емітер -> GND
//   +5 В -- 10 Ом -- 10 Ом -- 10 Ом -- колектор 2N2222A
//   GPIO6 -- 220 Ом -- світлодіод -- GND
//   GND джерела 5 В і GND плати з'єднані.
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"

#define NTC_CHANNEL  ADC_CHANNEL_3   // GPIO4, термістор
#define HEATER_GPIO  5               // база транзистора через 1 кОм (ШІМ)
#define LED_GPIO     GPIO_NUM_6      // світлодіод: світиться, коли нагрівач працює
#define BUTTON_GPIO  GPIO_NUM_0      // кнопка BOOT: наступний режим P -> PI -> PID
#define CMD_UART     UART_NUM_0      // UART консолі: Teleplot і команди

#define HEATER_CH    LEDC_CHANNEL_0
#define DUTY_MAX     1023            // максимальне заповнення ШІМ (10 біт)
// 100 мс не кратні періоду ШІМ, тому виміри потрапляють у різні фази ШІМ і фільтр
// усереднює заваду від нагрівача. При 1000 Гц фаза була б завжди та сама.
#define PWM_HZ       1013

// Термістор
#define VCC_MV       3300.0f         // живлення дільника
#define R_FIXED      10000.0f        // резистор між 3V3 і GPIO4
#define NTC_R24      10456.0f        // опір термістора при 24 °C (10 кОм при 25 °C)
#define NTC_BETA     3950.0f
#define T24_K        297.15f         // 24 °C у кельвінах
#define SENSOR_MIN_MV  100           // менше: коротке замикання термістора
#define SENSOR_MAX_MV  2900          // більше: обрив термістора

// Час. Раз на 100 мс робимо один вимір АЦП і додаємо його у фільтр ковзного середнього.
// Теплові процеси повільні, тому регулюємо раз на секунду за виходом фільтра.
#define SAMPLE_MS    100             // період вимірювання та опитування кнопки і команд
#define SAMPLES      10              // вимірів на один крок регулятора
#define MA_SIZE      20              // вікно фільтра: 20 вимірів = 2 с, затримка ~1 с
#define DT_S         (SAMPLE_MS * SAMPLES / 1000.0f)   // крок регулятора, с

// Регулятор. Вихід u: 0.0 = нагрів вимкнено, 1.0 = повна потужність.
#define SETPOINT     27.0f           // задана температура, °C
#define SETPOINT_MAX 50.0f           // найбільша ціль, яку приймає команда sp
#define PV_MAX       60.0f           // захист: вище цієї температури нагрів вимкнено
#define KP           1.35f           // 1/°C
#define KI           0.048f          // 1/(°C*с)
#define KD           2.7f            // с/°C

typedef enum {
    MODE_P,
    MODE_PI,
    MODE_PID,
    MODE_OFF,   // нагрів вимкнено: охолодження перед наступним дослідом
} run_mode_t;

typedef enum {
    FAULT_NONE,
    FAULT_SENSOR,     // обрив або коротке замикання термістора
    FAULT_OVERHEAT,   // температура вище PV_MAX
} fault_t;

// Стан одного кроку регулятора: для графіка
typedef struct {
    float pv;         // поточна температура, °C
    float u;          // потужність нагріву, 0..1
    float p, i, d;    // внески складових у вихід
    fault_t fault;
} state_t;

static const char *const mode_names[] = { "P", "PI", "PID", "OFF" };

static adc_oneshot_unit_handle_t adc;    // дескриптор модуля АЦП
static adc_cali_handle_t adc_cali;       // калібрування АЦП: відліки -> мВ
static float setpoint = SETPOINT;        // задана температура
static float kp = KP, ki = KI, kd = KD;  // поточні коефіцієнти
static run_mode_t mode = MODE_PID;
static float i_out = 0.0f;               // внесок I, одразу в одиницях виходу
static bool have_previous = false;       // чи є попередній вимір для D

// Напруга на термісторі, мВ: один вимір АЦП
static int read_ntc_mv(void)
{
    int raw = 0;
    int mv = 0;
    ESP_ERROR_CHECK(adc_oneshot_read(adc, NTC_CHANNEL, &raw));
    ESP_ERROR_CHECK(adc_cali_raw_to_voltage(adc_cali, raw, &mv));
    return mv;
}

// Фільтр ковзного середнього (MA): середнє останніх MA_SIZE вимірів
typedef struct {
    int buf[MA_SIZE];   // кільцевий буфер вимірів
    int sum;            // сума вимірів у буфері
    int count;          // скільки вимірів у буфері (до MA_SIZE після старту)
    int pos;            // місце для наступного виміру
} ma_filter_t;

static float ma_update(ma_filter_t *f, int value)
{
    if (f->count == MA_SIZE) {
        f->sum -= f->buf[f->pos];   // буфер повний: віднімаємо найстаріший вимір
    } else {
        f->count++;
    }
    f->buf[f->pos] = value;
    f->sum += value;
    f->pos = (f->pos + 1) % MA_SIZE;
    return (float)f->sum / f->count;
}

static bool sensor_ok(float mv)
{
    return mv >= SENSOR_MIN_MV && mv <= SENSOR_MAX_MV;
}

// Напруга -> опір термістора -> температура (формула з коефіцієнтом B)
static float mv_to_celsius(float mv)
{
    float r = R_FIXED * mv / (VCC_MV - mv);
    float inv_t = 1.0f / T24_K + logf(r / NTC_R24) / NTC_BETA;
    return 1.0f / inv_t - 273.15f;
}

// Потужність нагрівача від 0 до 1. Світлодіод світиться, коли нагрівач працює.
static void set_heater(float u)
{
    uint32_t duty = (uint32_t)(u * DUTY_MAX);
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, HEATER_CH, duty));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, HEATER_CH));
    ESP_ERROR_CHECK(gpio_set_level(LED_GPIO, duty > 0));
}

// Налаштування ШІМ, АЦП, кнопки та UART для команд
static void hw_init(void)
{
    ledc_timer_config_t timer = {       // таймер ШІМ: 10 біт
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = PWM_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t channel = {   // канал нагрівача, старт із вимкненим нагрівом
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = HEATER_CH,
        .timer_sel = LEDC_TIMER_0,
        .gpio_num = HEATER_GPIO,
        .duty = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel));

    gpio_config_t led = {               // вихід світлодіода
        .pin_bit_mask = 1ULL << LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&led));

    adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
    adc_oneshot_chan_cfg_t chan = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, NTC_CHANNEL, &chan));
    adc_cali_curve_fitting_config_t cali = {
        .unit_id = ADC_UNIT_1,
        .chan = NTC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_cali_create_scheme_curve_fitting(&cali, &adc_cali));

    gpio_config_t button = {            // вхід кнопки з підтягуванням до живлення
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&button));

    // Драйвер UART: читаємо команди без очікування, printf іде через драйвер
    uart_wait_tx_idle_polling(CMD_UART);
    ESP_ERROR_CHECK(uart_driver_install(CMD_UART, 256, 2048, 0, NULL, 0));
    uart_vfs_dev_use_driver(CMD_UART);
}

// Збирає рядок з UART, не чекає. Повертає true, коли рядок завершено.
static bool read_line(char *out, size_t size)
{
    static char line[32];   // рядок, що приходить
    static size_t len = 0;  // кількість символів у рядку
    uint8_t c = 0;
    while (uart_read_bytes(CMD_UART, &c, 1, 0) == 1) {
        if (c == '\r' || c == '\n') {
            if (len == 0) {
                continue;   // порожній рядок або друга половина CRLF
            }
            line[len] = '\0';
            strncpy(out, line, size - 1);
            out[size - 1] = '\0';
            len = 0;
            return true;
        }
        if (len < sizeof(line) - 1) {
            line[len++] = (char)c;
        }
    }
    return false;
}

// Коефіцієнти з урахуванням режиму: вимкнена складова має 0
static float active_ki(void)
{
    return (mode == MODE_PI || mode == MODE_PID) ? ki : 0.0f;
}

static float active_kd(void)
{
    return (mode == MODE_PID) ? kd : 0.0f;
}

static void print_settings(void)
{
    printf("mode=%s sp=%.1f kp=%.3f ki=%.4f kd=%.3f\n",
           mode_names[mode], setpoint, kp, active_ki(), active_kd());
}

// Новий режим починає дослід з нульовим інтегралом
static void set_mode(run_mode_t next)
{
    mode = next;
    i_out = 0.0f;
    print_settings();
}

static void handle_command(const char *cmd)
{
    char name[8] = "";
    float value = 0.0f;
    int n = sscanf(cmd, "%7s %f", name, &value);

    if (n == 1) {
        if (strcmp(name, "p") == 0) {
            set_mode(MODE_P);
            return;
        } else if (strcmp(name, "pi") == 0) {
            set_mode(MODE_PI);
            return;
        } else if (strcmp(name, "pid") == 0) {
            set_mode(MODE_PID);
            return;
        } else if (strcmp(name, "off") == 0) {
            set_mode(MODE_OFF);
            return;
        }
    } else if (n == 2 && value >= 0.0f) {   // від'ємні значення та nan не приймаємо
        if (strcmp(name, "kp") == 0) {
            kp = value;
            print_settings();
            return;
        } else if (strcmp(name, "ki") == 0) {
            ki = value;
            print_settings();
            return;
        } else if (strcmp(name, "kd") == 0) {
            kd = value;
            print_settings();
            return;
        } else if (strcmp(name, "sp") == 0 && value <= SETPOINT_MAX) {
            setpoint = value;
            print_settings();
            return;
        }
    }
    printf("unknown command or bad value: %s\n", cmd);
}

// Один крок регулятора (раз на DT_S). mv - напруга на термісторі після фільтра.
static state_t control_step(float mv, bool samples_ok)
{
    static float previous = 0.0f;   // попередня температура (для D)
    state_t s = { 0 };

    if (!samples_ok) {
        s.fault = FAULT_SENSOR;
    } else {
        s.pv = mv_to_celsius(mv);
        if (s.pv > PV_MAX) {
            s.fault = FAULT_OVERHEAT;
        }
    }
    if (s.fault != FAULT_NONE) {
        i_out = 0.0f;
        have_previous = false;
        return s;                   // u = 0: нагрів вимкнено
    }

    float error = setpoint - s.pv;
    // D рахуємо за вимірюванням, щоб не було ривка під час зміни цілі
    float derivative = have_previous ? -(s.pv - previous) / DT_S : 0.0f;
    previous = s.pv;
    have_previous = true;
    if (mode == MODE_OFF) {
        return s;
    }

    s.p = kp * error;
    s.d = active_kd() * derivative;
    if (active_ki() == 0.0f) {
        i_out = 0.0f;
    }
    float next_i = i_out + active_ki() * error * DT_S;   // кандидат на новий внесок I
    s.u = s.p + next_i + s.d;

    // Anti-windup: інтеграл не росте, коли потужність уже 100 %. Зменшуватися він може
    // завжди, інакше під час перегріву I лишається завеликим і коливання ростуть.
    if (!(s.u > 1.0f && error > 0)) {
        i_out = next_i;
    }
    // Внесок I лишається в межах потужності нагрівача
    if (i_out > 1.0f) i_out = 1.0f;
    if (i_out < 0.0f) i_out = 0.0f;
    s.i = i_out;

    // Нагрівач не вміє охолоджувати, тому нижня межа 0
    if (s.u > 1.0f) s.u = 1.0f;
    if (s.u < 0.0f) s.u = 0.0f;
    return s;
}

// Формат Teleplot. Внески p, i, d показують роль кожної складової.
static void plot(const state_t *s)
{
    if (s->fault == FAULT_SENSOR) {
        printf("FAULT: термістор, перевірте дроти. Нагрів вимкнено\n");
        return;
    }
    if (s->fault == FAULT_OVERHEAT) {
        printf("FAULT: температура вище %.0f C. Нагрів вимкнено\n", PV_MAX);
    }
    printf(">sp:%.2f\n>pv:%.2f\n>error:%.2f\n>power:%.1f\n",
           setpoint, s->pv, setpoint - s->pv, s->u * 100);
    printf(">p:%.1f\n>i:%.1f\n>d:%.1f\n", s->p * 100, s->i * 100, s->d * 100);
}

void app_main(void)
{
    hw_init();

    // Нагрів ще вимкнено: якщо плата холодна, це температура кімнати
    int start_mv = read_ntc_mv();
    if (sensor_ok(start_mv)) {
        float room = mv_to_celsius(start_mv);
        printf("start temperature: %.1f C\n", room);
        if (setpoint < room + 5.0f || setpoint > room + 10.0f) {
            printf("WARNING: ціль %.1f C не в межах +5..10 C, задайте sp %.1f\n",
                   setpoint, room + 8.0f);
        }
    }
    printf("commands: p, pi, pid, off, sp <C>, kp <x>, ki <x>, kd <x>\n");
    print_settings();

    bool was_pressed = false;   // стан кнопки на минулому опитуванні
    ma_filter_t filter = { 0 }; // фільтр напруги термістора
    float mv_avg = 0.0f;        // вихід фільтра
    bool samples_ok = true;     // чи всі виміри кроку справні
    int samples = 0;

    TickType_t wake = xTaskGetTickCount();   // час пробудження для рівного періоду

    while (true) {
        bool pressed = gpio_get_level(BUTTON_GPIO) == 0;   // натиснута кнопка дає 0
        if (pressed && !was_pressed) {                     // лише момент натискання
            set_mode(mode >= MODE_PID ? MODE_P : mode + 1);
        }
        was_pressed = pressed;

        char cmd[32];
        if (read_line(cmd, sizeof(cmd))) {
            handle_command(cmd);
        }

        int mv = read_ntc_mv();
        if (sensor_ok(mv)) {
            mv_avg = ma_update(&filter, mv);
        } else {
            samples_ok = false;
            filter = (ma_filter_t){ 0 };   // після несправності починаємо з порожнього буфера
        }
        samples++;

        if (samples == SAMPLES) {
            state_t s = control_step(mv_avg, samples_ok);
            set_heater(s.u);
            if (samples_ok) {
                printf(">raw:%.2f\n", mv_to_celsius(mv));   // один вимір без фільтра
            }
            plot(&s);
            samples_ok = true;
            samples = 0;
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(SAMPLE_MS));
    }
}
