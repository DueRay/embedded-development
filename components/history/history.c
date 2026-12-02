#include <stdlib.h>
#include "history.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "history";

static record_t *s_buf;
static size_t s_cap;
static size_t s_head;      // індекс, куди піде наступний запис
static size_t s_count;

esp_err_t history_init(size_t capacity)
{
    if (s_buf) {
        return ESP_ERR_INVALID_STATE;
    }
    if (capacity == 0) {
        capacity = CONFIG_HISTORY_CAPACITY;
    }
    s_buf = calloc(capacity, sizeof(record_t));
    if (!s_buf) {
        return ESP_ERR_NO_MEM;
    }
    s_cap = capacity;
    ESP_LOGI(TAG, "Буфер: %u записів по %u байт = %u байт",
             (unsigned)s_cap, (unsigned)sizeof(record_t), (unsigned)(s_cap * sizeof(record_t)));
    return ESP_OK;
}

bool history_add(const record_t *rec)
{
    bool overwrite = s_count == s_cap;
    s_buf[s_head] = *rec;
    s_head = (s_head + 1) % s_cap;
    if (!overwrite) {
        s_count++;
    }
    return overwrite;
}

size_t history_count(void)
{
    return s_count;
}

size_t history_capacity(void)
{
    return s_cap;
}

bool history_get_newest(size_t n, record_t *out)
{
    if (n >= s_count) {
        return false;
    }
    *out = s_buf[(s_head + s_cap - 1 - n) % s_cap];
    return true;
}

size_t history_copy(record_t *dst, size_t max)
{
    size_t n = s_count < max ? s_count : max;
    size_t oldest = (s_head + s_cap - s_count) % s_cap;
    for (size_t i = 0; i < n; i++) {
        dst[i] = s_buf[(oldest + i) % s_cap];
    }
    return n;
}

void history_clear(void)
{
    s_head = 0;
    s_count = 0;
}
