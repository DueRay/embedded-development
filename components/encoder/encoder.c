#include "encoder.h"
#include "driver/pulse_cnt.h"
#include "esp_timer.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "encoder";

#define POLL_US          5000      // період опитування
#define BTN_DEBOUNCE_MS  30        // кнопка має бути стабільною стільки часу
#define PCNT_LIMIT       1000      // межа апаратного лічильника, далі значення накопичує драйвер
#define GLITCH_NS        10000     // апаратний фільтр завад, нс (максимум ~12.7 мкс)
#define QUEUE_LEN        16

static encoder_config_t s_cfg;
static pcnt_unit_handle_t s_pcnt;
static QueueHandle_t s_queue;
static esp_timer_handle_t s_timer;
static int s_pos;                  // значення лічильника в останньому положенні фіксації

const char *encoder_event_name(encoder_event_t ev)
{
    switch (ev) {
    case ENC_CW:    return "ENC_CW";
    case ENC_CCW:   return "ENC_CCW";
    case ENC_PRESS: return "ENC_PRESS";
    default:        return "?";
    }
}

static void push(encoder_event_t ev)
{
    /* Таймаут 0: якщо черга повна, подію відкидаємо, але таймер не блокуємо */
    if (xQueueSend(s_queue, &ev, 0) != pdTRUE) {
        ESP_LOGD(TAG, "Черга повна, подія %s втрачена", encoder_event_name(ev));
    }
}

/* Клік зараховується тільки після повного кроку від останнього положення (гістерезис),
 * тому брязкіт на межі не дає хибної зміни напрямку. */
static void poll_rotation(void)
{
    int count = 0;
    if (pcnt_unit_get_count(s_pcnt, &count) != ESP_OK) {
        return;
    }
    while (count - s_pos >= s_cfg.edges_per_detent) {
        s_pos += s_cfg.edges_per_detent;
        push(s_cfg.reverse ? ENC_CCW : ENC_CW);
    }
    while (s_pos - count >= s_cfg.edges_per_detent) {
        s_pos -= s_cfg.edges_per_detent;
        push(s_cfg.reverse ? ENC_CW : ENC_CCW);
    }
}

static void poll_button(void)
{
    static int stable = 1;       // підтверджений рівень (1 = відпущена)
    static int last_raw = 1;
    static int same_ms = 0;

    int raw = gpio_get_level(s_cfg.pin_sw);
    if (raw != last_raw) {
        last_raw = raw;
        same_ms = 0;
        return;
    }
    if (raw == stable) {
        return;
    }
    same_ms += POLL_US / 1000;
    if (same_ms < BTN_DEBOUNCE_MS) {
        return;
    }
    stable = raw;
    if (stable == 0) {
        push(ENC_PRESS);
    }
}

static void timer_cb(void *arg)
{
    poll_rotation();
    poll_button();
}

static esp_err_t pcnt_setup(void)
{
    /* accum_count: драйвер додає межу до накопиченого значення, коли лічильник її досягає */
    pcnt_unit_config_t unit_cfg = {
        .high_limit = PCNT_LIMIT,
        .low_limit  = -PCNT_LIMIT,
        .flags.accum_count = 1,
    };
    ESP_RETURN_ON_ERROR(pcnt_new_unit(&unit_cfg, &s_pcnt), TAG, "pcnt_new_unit");

    pcnt_glitch_filter_config_t filter_cfg = { .max_glitch_ns = GLITCH_NS };
    ESP_RETURN_ON_ERROR(pcnt_unit_set_glitch_filter(s_pcnt, &filter_cfg), TAG, "glitch filter");

    /* Канал A рахує фронти A за рівнем B, канал B рахує фронти B за рівнем A (X4).
     * Брязкіт одного контакту дає +1/-1, і ці значення компенсують одне одне. */
    pcnt_chan_config_t chan_a_cfg = { .edge_gpio_num = s_cfg.pin_a, .level_gpio_num = s_cfg.pin_b };
    pcnt_chan_config_t chan_b_cfg = { .edge_gpio_num = s_cfg.pin_b, .level_gpio_num = s_cfg.pin_a };
    pcnt_channel_handle_t chan_a = NULL;
    pcnt_channel_handle_t chan_b = NULL;
    ESP_RETURN_ON_ERROR(pcnt_new_channel(s_pcnt, &chan_a_cfg, &chan_a), TAG, "channel A");
    ESP_RETURN_ON_ERROR(pcnt_new_channel(s_pcnt, &chan_b_cfg, &chan_b), TAG, "channel B");

    ESP_RETURN_ON_ERROR(pcnt_channel_set_edge_action(chan_a,
        PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE), TAG, "edge A");
    ESP_RETURN_ON_ERROR(pcnt_channel_set_level_action(chan_a,
        PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE), TAG, "level A");
    ESP_RETURN_ON_ERROR(pcnt_channel_set_edge_action(chan_b,
        PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE), TAG, "edge B");
    ESP_RETURN_ON_ERROR(pcnt_channel_set_level_action(chan_b,
        PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE), TAG, "level B");

    /* Драйвер PCNT не вмикає підтяжку, тому вмикаємо внутрішню */
    ESP_RETURN_ON_ERROR(gpio_pullup_en(s_cfg.pin_a), TAG, "pull-up A");
    ESP_RETURN_ON_ERROR(gpio_pullup_en(s_cfg.pin_b), TAG, "pull-up B");

    /* Точки спостереження на межах потрібні для накопичення (accum_count) */
    ESP_RETURN_ON_ERROR(pcnt_unit_add_watch_point(s_pcnt, PCNT_LIMIT), TAG, "watch +");
    ESP_RETURN_ON_ERROR(pcnt_unit_add_watch_point(s_pcnt, -PCNT_LIMIT), TAG, "watch -");

    ESP_RETURN_ON_ERROR(pcnt_unit_enable(s_pcnt), TAG, "enable");
    ESP_RETURN_ON_ERROR(pcnt_unit_clear_count(s_pcnt), TAG, "clear");
    ESP_RETURN_ON_ERROR(pcnt_unit_start(s_pcnt), TAG, "start");
    s_pos = 0;
    return ESP_OK;
}

esp_err_t encoder_init(const encoder_config_t *cfg, QueueHandle_t *out_queue)
{
    if (s_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg = *cfg;
    if (s_cfg.edges_per_detent != 2) {
        s_cfg.edges_per_detent = 4;
    }

    s_queue = xQueueCreate(QUEUE_LEN, sizeof(encoder_event_t));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(pcnt_setup(), TAG, "PCNT");

    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << s_cfg.pin_sw,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&btn), TAG, "button GPIO");

    const esp_timer_create_args_t targs = {
        .callback = timer_cb,
        .name = "encoder",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&targs, &s_timer), TAG, "timer");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(s_timer, POLL_US), TAG, "timer start");

    ESP_LOGI(TAG, "A=GPIO%d, B=GPIO%d, SW=GPIO%d, %d фронти на клік",
             s_cfg.pin_a, s_cfg.pin_b, s_cfg.pin_sw, s_cfg.edges_per_detent);
    *out_queue = s_queue;
    return ESP_OK;
}
