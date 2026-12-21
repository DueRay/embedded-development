#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"

#define LED_GPIO     6               // вивід світлодіода (ШІМ)
#define BUTTON_GPIO  GPIO_NUM_0      // кнопка BOOT
#define LDR_CHANNEL  ADC_CHANNEL_4   // GPIO5, фоторезистор
#define DUTY_MAX     1023            // максимальне заповнення ШІМ (10 біт)
#define DT_MS        20              // період регулювання, мс
#define DT_S         (DT_MS / 1000.0f)   // той самий період у секундах
#define SETPOINT     3000            // задана освітленість у відліках АЦП
#define CMD_UART     UART_NUM_0      // UART консолі: Teleplot і команди

// Метод 1: ручний підбір (експериментально), значення за замовчуванням.
// 1) Ki = Kd = 0: збільшуємо Kp, поки контур не почне коливатися (тут 0.1),
//    і беремо в 3-5 разів менше значення.
// 2) Додаємо Ki: статична помилка зникає, перерегулювання немає.
// 3) Пробуємо Kd: тут D підсилює шум і розгойдує контур, тому Kd = 0.
// Результат на платі: вихід на 3000 за ~120 мс, стабільно і на 2500.
// Команди kp/ki/kd/sp змінюють коефіцієнти без перепрошивки.
#define MANUAL_KP  0.02f
#define MANUAL_KI  1.5f
#define MANUAL_KD  0.0f

// Метод 2: Зіглер-Ніколс (команда zn).
// П-регулятор зі зміщенням: duty = bias + Kp * error. Kp росте кроками,
// поки коливання не стануть незатухаючими: Ku = цей Kp, Tu = їх період.
// Потім zn_rules() рахує коефіцієнти і застосовує правило PI.
#define ZN_KP_START     0.01f   // початковий Kp
#define ZN_KP_FACTOR    1.15f   // множник Kp між етапами
#define ZN_KP_LIMIT     2.0f    // Kp, після якого зупиняємо пошук
#define ZN_STAGE_STEPS  75      // тривалість етапу: 1.5 с
#define ZN_SKIP_STEPS   25      // перші 0.5 с етапу не аналізуємо
#define ZN_WINDOW       (ZN_STAGE_STEPS - ZN_SKIP_STEPS)
// Поріг розмаху коливань, відліки АЦП. Шум дає до ~85. Вихід обрізається на duty = 0,
// тому розмах біля межі стійкості лише ~170: поріг 200 завищував Ku в 1.7 раза.
#define ZN_MIN_PP       120
#define ZN_HYST         20      // гістерезис перетину середнього (шум АЦП)

typedef struct {
    float kp, ki, kd;
} gains_t;

typedef enum {
    MODE_PID,   // звичайне регулювання
    MODE_ZN,    // експеримент Зіглера-Ніколса
} run_mode_t;

static adc_oneshot_unit_handle_t adc;   // дескриптор модуля АЦП
static gains_t gains = { MANUAL_KP, MANUAL_KI, MANUAL_KD };   // поточні коефіцієнти
static float integral = 0.0f;           // накопичена помилка
static float duty_avg = 0.0f;           // середнє заповнення (зміщення для ZN)

// Читання освітленості: середнє з 16 вимірів для зменшення шуму
static int read_light(void)
{
    int sum = 0;   // сума вимірів
    int raw = 0;   // один сирий вимір АЦП
    for (int i = 0; i < 16; i++) {
        ESP_ERROR_CHECK(adc_oneshot_read(adc, LDR_CHANNEL, &raw));
        sum += raw;
    }
    return sum / 16;
}

// Встановлення яскравості: duty від 0 до DUTY_MAX
static void set_led(int duty)
{
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0));
}

// Налаштування ШІМ, АЦП, кнопки та UART для команд
static void hw_init(void)
{
    ledc_timer_config_t timer = {       // таймер ШІМ: 10 біт, 5 кГц
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t channel = {   // канал ШІМ на виводі світлодіода
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .gpio_num = LED_GPIO,
        .duty = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel));

    adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };  // модуль АЦП 1
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
    adc_oneshot_chan_cfg_t chan = {     // канал АЦП фоторезистора
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, LDR_CHANNEL, &chan));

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

// Нові коефіцієнти без ривка виходу: інтегральна складова зберігає свій внесок
static void apply_gains(gains_t next)
{
    float i_out = (gains.ki > 0.0f) ? gains.ki * integral : duty_avg;   // внесок I
    gains = next;
    integral = (gains.ki > 0.0f) ? i_out / gains.ki : 0.0f;
    printf("gains: Kp=%.4f Ki=%.3f Kd=%.5f\n", gains.kp, gains.ki, gains.kd);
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

// Аналіз етапу ZN: чи є незатухаючі коливання, і який їх період
static bool zn_analyze(const int *x, int n, float *period_s)
{
    int half = n / 2;
    int min1 = x[0], max1 = x[0];          // розмах першої половини вікна
    int min2 = x[half], max2 = x[half];    // розмах другої половини вікна
    long sum = 0;
    for (int i = 0; i < n; i++) {
        sum += x[i];
        if (i < half) {
            if (x[i] < min1) min1 = x[i];
            if (x[i] > max1) max1 = x[i];
        } else {
            if (x[i] < min2) min2 = x[i];
            if (x[i] > max2) max2 = x[i];
        }
    }
    int pp1 = max1 - min1;
    int pp2 = max2 - min2;
    // Незатухаючі: розмах великий і за вікно не зменшився більше ніж на 20%
    if (pp2 < ZN_MIN_PP || pp2 * 10 < pp1 * 8) {
        return false;
    }

    // Період: перетини середнього значення з гістерезисом
    int mean = (int)(sum / n);
    int side = 0;          // +1 вище середнього, -1 нижче
    int crossings = 0;     // кількість перетинів
    int first = -1;        // крок першого перетину
    int last = -1;         // крок останнього перетину
    for (int i = 0; i < n; i++) {
        int now;
        if (x[i] > mean + ZN_HYST) {
            now = 1;
        } else if (x[i] < mean - ZN_HYST) {
            now = -1;
        } else {
            continue;
        }
        if (side != 0 && now != side) {
            crossings++;
            if (first < 0) first = i;
            last = i;
        }
        side = now;
    }
    if (crossings < 4) {
        return false;
    }
    // Між першим і останнім перетином (crossings - 1) півперіодів
    *period_s = 2.0f * (last - first) * DT_S / (crossings - 1);
    return true;
}

// Коефіцієнти за правилами Зіглера-Ніколса. Друкуємо всі варіанти, застосовуємо PI.
// Тут Tu = 40 мс, лише 2 кроки регулювання. Класичний PID дає Ti = Tu/2 = 1 крок
// і Td = Tu/8 < 1 кроку: на платі такий контур коливається біля 3000.
// PI на тих самих Ku і Tu стабільний: ~300 мс до цілі, перерегулювання ~3%.
static gains_t zn_rules(float ku, float tu)
{
    printf("ZN: Ku=%.4f Tu=%.3f s\n", ku, tu);
    printf("ZN P        : Kp=%.4f\n", 0.5f * ku);
    printf("ZN PID      : Kp=%.4f Ki=%.3f Kd=%.5f (класичний)\n",
           0.6f * ku, 1.2f * ku / tu, 0.075f * ku * tu);
    printf("ZN PID no-OS: Kp=%.4f Ki=%.3f Kd=%.5f (без перерегулювання)\n",
           0.2f * ku, 0.4f * ku / tu, 0.0667f * ku * tu);
    gains_t g = {
        .kp = 0.45f * ku,           // Kp = 0.45 Ku
        .ki = 0.54f * ku / tu,      // Ti = Tu / 1.2,  Ki = Kp / Ti
        .kd = 0.0f,
    };
    printf("ZN PI       : Kp=%.4f Ki=%.3f (застосовано)\n", g.kp, g.ki);
    return g;
}

void app_main(void)
{
    hw_init();

    // Калібрування: діапазон освітленості, досяжний у поточній кімнаті
    set_led(0);
    vTaskDelay(pdMS_TO_TICKS(1000));
    int lo = read_light();   // освітленість з вимкненим світлодіодом
    set_led(DUTY_MAX);
    vTaskDelay(pdMS_TO_TICKS(1000));
    int hi = read_light();   // освітленість при максимальній яскравості
    printf("calibration: min=%d max=%d\n", lo, hi);
    if (hi - lo < 100) {
        printf("WARNING: датчик майже не бачить світлодіод, перевірте схему\n");
    }
    if (SETPOINT <= lo || SETPOINT >= hi) {
        printf("WARNING: ціль %d поза діапазоном %d..%d\n", SETPOINT, lo, hi);
    }
    printf("commands: kp <x>, ki <x>, kd <x>, sp <n>, zn, manual\n");

    // Задана освітленість (setpoint) у відліках АЦП. Це ціль для фоторезистора,
    // а не яскравість світлодіода. Кнопка BOOT дає кроки +-500 для перевірки.
    int targets[] = { SETPOINT, SETPOINT + 500, SETPOINT - 500 };
    int index = 0;                  // номер поточної цілі, змінюється кнопкою BOOT
    int previous = read_light();    // попередній вимір (для D)
    bool was_pressed = false;       // стан кнопки на минулому кроці
    run_mode_t mode = MODE_PID;     // режим роботи

    float zn_kp = 0.0f;             // Kp поточного етапу ZN
    float zn_bias = 0.0f;           // зміщення П-регулятора ZN
    int zn_step = 0;                // крок усередині етапу ZN
    int zn_buf[ZN_WINDOW];          // виміри етапу ZN для аналізу

    TickType_t wake = xTaskGetTickCount();   // час пробудження для рівного періоду

    while (true) {
        bool pressed = gpio_get_level(BUTTON_GPIO) == 0;   // натиснута кнопка дає 0
        if (pressed && !was_pressed && mode == MODE_PID) {   // лише момент натискання
            index = (index + 1) % 3;
        }
        was_pressed = pressed;

        char cmd[32];
        if (read_line(cmd, sizeof(cmd))) {
            char name[8] = "";
            float value = 0.0f;
            int n = sscanf(cmd, "%7s %f", name, &value);
            gains_t next = gains;
            if (n == 2 && strcmp(name, "kp") == 0) {
                next.kp = value;
                apply_gains(next);
            } else if (n == 2 && strcmp(name, "ki") == 0) {
                next.ki = value;
                apply_gains(next);
            } else if (n == 2 && strcmp(name, "kd") == 0) {
                next.kd = value;
                apply_gains(next);
            } else if (n == 2 && strcmp(name, "sp") == 0) {
                targets[index] = (int)value;
            } else if (n == 1 && strcmp(name, "manual") == 0) {
                mode = MODE_PID;
                apply_gains((gains_t){ MANUAL_KP, MANUAL_KI, MANUAL_KD });
            } else if (n == 1 && strcmp(name, "zn") == 0) {
                mode = MODE_ZN;
                zn_kp = ZN_KP_START;
                zn_bias = duty_avg;   // заповнення, яке тримало ціль
                zn_step = 0;
                printf("ZN: start, bias=%.1f\n", zn_bias);
            } else {
                printf("unknown command: %s\n", cmd);
            }
        }

        int light = read_light();   // поточна освітленість
        // targets[index] - задана освітленість, light - виміряна (на графіку sp і light)
        float error = targets[index] - light;
        float out;   // вихід регулятора

        if (mode == MODE_ZN) {
            // П-регулятор зі зміщенням, I і D вимкнено
            out = zn_bias + zn_kp * error;
            if (zn_step >= ZN_SKIP_STEPS) {
                zn_buf[zn_step - ZN_SKIP_STEPS] = light;
            }
            zn_step++;
            if (zn_step == ZN_STAGE_STEPS) {
                float tu = 0.0f;
                if (zn_analyze(zn_buf, ZN_WINDOW, &tu)) {
                    mode = MODE_PID;
                    duty_avg = zn_bias;   // інтеграл стартує з робочого заповнення
                    gains.ki = 0.0f;
                    apply_gains(zn_rules(zn_kp, tu));
                } else if (zn_kp * ZN_KP_FACTOR > ZN_KP_LIMIT) {
                    mode = MODE_PID;
                    printf("ZN: коливань немає до Kp=%.2f, залишаємо старі коефіцієнти\n", zn_kp);
                } else {
                    zn_kp *= ZN_KP_FACTOR;
                    zn_step = 0;
                }
            }
        } else {
            // D рахуємо за вимірюванням, щоб не було ривка під час зміни цілі
            float derivative = -(light - previous) / DT_S;
            float next_integral = integral + error * DT_S;   // кандидат на новий інтеграл
            out = gains.kp * error + gains.ki * next_integral + gains.kd * derivative;

            // Anti-windup: не накопичуємо інтеграл, коли вихід уже на межі
            if (!((out > DUTY_MAX && error > 0) || (out < 0 && error < 0))) {
                integral = next_integral;
            }
        }
        previous = light;

        // Обмежуємо вихід діапазоном ШІМ
        if (out > DUTY_MAX) out = DUTY_MAX;
        if (out < 0) out = 0;
        set_led((int)out);
        if (mode == MODE_PID) {
            duty_avg += (out - duty_avg) * 0.05f;   // середнє за ~0.4 с
        }

        // Кожен крок (50 Гц), формат Teleplot: так видно навіть коливання 25 Гц
        printf(">sp:%d\n>light:%d\n>duty:%d\n", targets[index], light, (int)out);
        if (mode == MODE_ZN) {
            printf(">zn_kp:%.4f\n", zn_kp);
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(DT_MS));
    }
}
