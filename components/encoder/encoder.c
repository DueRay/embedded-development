#include "encoder.h"
#include "driver/pulse_cnt.h"
#include "esp_timer.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "encoder";

#define BTN_DEBOUNCE_US  30000     // кнопка має бути стабільною стільки часу
#define PCNT_LIMIT       1000      // межа апаратного лічильника, далі значення накопичує драйвер
#define GLITCH_NS        10000     // апаратний фільтр завад, нс (максимум ~12.7 мкс)

static encoder_config_t s_cfg;
static pcnt_unit_handle_t s_pcnt;
static int s_pos;                  // значення лічильника в останньому положенні фіксації

/* Стан кнопки для антибрязкоту */
static int s_btn_stable = 1;       // підтверджений рівень (1 = відпущена)
static int s_btn_raw = 1;          // останній прочитаний рівень
static int64_t s_btn_change_us;    // час останньої зміни рівня

const char *encoder_event_name(encoder_event_t ev)
{
    switch (ev) {
    case ENC_CW:    return "ENC_CW";
    case ENC_CCW:   return "ENC_CCW";
    case ENC_PRESS: return "ENC_PRESS";
    default:        return "?";
    }
}

/* Повертає true, коли кнопку натиснули. Рівень має бути стабільним BTN_DEBOUNCE_US. */
static bool poll_button(void)
{
    int64_t now = esp_timer_get_time();
    int raw = gpio_get_level(s_cfg.pin_sw);
    if (raw != s_btn_raw) {
        s_btn_raw = raw;
        s_btn_change_us = now;
        return false;
    }
    if (raw == s_btn_stable || now - s_btn_change_us < BTN_DEBOUNCE_US) {
        return false;
    }
    s_btn_stable = raw;
    return s_btn_stable == 0;
}

/* Клік зараховується тільки після повного кроку від останнього положення (гістерезис),
 * тому брязкіт на межі не дає хибної зміни напрямку. Один клік за виклик. */
static bool poll_rotation(encoder_event_t *ev)
{
    int count = 0;
    if (pcnt_unit_get_count(s_pcnt, &count) != ESP_OK) {
        return false;
    }
    if (count - s_pos >= s_cfg.edges_per_detent) {
        s_pos += s_cfg.edges_per_detent;
        *ev = s_cfg.reverse ? ENC_CCW : ENC_CW;
        return true;
    }
    if (s_pos - count >= s_cfg.edges_per_detent) {
        s_pos -= s_cfg.edges_per_detent;
        *ev = s_cfg.reverse ? ENC_CW : ENC_CCW;
        return true;
    }
    return false;
}

bool encoder_poll(encoder_event_t *ev)
{
    if (!s_pcnt) {
        return false;
    }
    if (poll_button()) {
        *ev = ENC_PRESS;
        return true;
    }
    return poll_rotation(ev);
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

esp_err_t encoder_init(const encoder_config_t *cfg)
{
    if (s_pcnt) {
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg = *cfg;
    if (s_cfg.edges_per_detent != 2) {
        s_cfg.edges_per_detent = 4;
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

    ESP_LOGI(TAG, "A=GPIO%d, B=GPIO%d, SW=GPIO%d, %d фронти на клік",
             s_cfg.pin_a, s_cfg.pin_b, s_cfg.pin_sw, s_cfg.edges_per_detent);
    return ESP_OK;
}
