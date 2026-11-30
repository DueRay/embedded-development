#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "uart_cmd.h"
#include "driver/uart_vfs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "uart_cmd";

#define RX_BUF_SIZE   256
#define TASK_STACK    6144      // обробник DUMP форматує рядки через printf
#define TASK_PRIO     4

static uart_port_t s_port;
static uart_cmd_handler_t s_handler;

const char *uart_cmd_help_text(void)
{
    return "Commands (Enter = CR or LF):\n"
           "  HELP                      list of commands\n"
           "  GET                       current time, T, H, P\n"
           "  SET YYYY-MM-DD HH:MM:SS   set the app time (RTC not changed)\n"
           "  DUMP                      print the history as CSV\n"
           "  CLEAR                     delete the history\n";
}

static const char *skip_spaces(const char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

/* Порівнює слово команди без урахування регістру. Після слова - кінець рядка або пробіл. */
static bool match_word(const char *s, const char *word, const char **rest)
{
    size_t n = strlen(word);
    for (size_t i = 0; i < n; i++) {
        if (toupper((unsigned char)s[i]) != word[i]) {
            return false;
        }
    }
    if (s[n] != '\0' && s[n] != ' ' && s[n] != '\t') {
        return false;
    }
    *rest = skip_spaces(s + n);
    return true;
}

bool uart_cmd_parse(const char *line, uart_cmd_t *out)
{
    memset(out, 0, sizeof(*out));
    const char *s = skip_spaces(line);
    const char *rest;
    if (*s == '\0') {
        return false;
    }

    static const struct { const char *word; uart_cmd_type_t type; } simple[] = {
        {"HELP", UART_CMD_HELP}, {"GET", UART_CMD_GET},
        {"DUMP", UART_CMD_DUMP}, {"CLEAR", UART_CMD_CLEAR},
    };
    for (size_t i = 0; i < sizeof(simple) / sizeof(simple[0]); i++) {
        if (match_word(s, simple[i].word, &rest)) {
            if (*rest != '\0') {
                out->type = UART_CMD_INVALID;
                out->error = "this command has no arguments";
            } else {
                out->type = simple[i].type;
            }
            return true;
        }
    }

    if (match_word(s, "SET", &rest)) {
        uart_cmd_datetime_t *d = &out->dt;
        int used = 0;
        int n = sscanf(rest, "%4d-%2d-%2d %2d:%2d:%2d%n",
                       &d->year, &d->month, &d->day, &d->hour, &d->min, &d->sec, &used);
        if (n != 6 || *skip_spaces(rest + used) != '\0') {
            out->type = UART_CMD_INVALID;
            out->error = "format: SET YYYY-MM-DD HH:MM:SS";
        } else {
            out->type = UART_CMD_SET;
        }
        return true;
    }

    out->type = UART_CMD_INVALID;
    out->error = "unknown command, type HELP";
    return true;
}

static void echo(const char *s, size_t n)
{
    uart_write_bytes(s_port, s, n);
}

static void uart_cmd_task(void *arg)
{
    char line[UART_CMD_LINE_MAX + 1];
    size_t len = 0;
    bool overflow = false;
    uint8_t rx[32];

    for (;;) {
        /* uart_read_bytes() чекає, поки прийде вся довжина. Тому спочатку чекаємо
         * один байт, а потім забираємо тільки те, що вже є в буфері. */
        int n = uart_read_bytes(s_port, rx, 1, portMAX_DELAY);
        if (n <= 0) {
            continue;
        }
        size_t avail = 0;
        uart_get_buffered_data_len(s_port, &avail);
        if (avail > 0) {
            size_t more = avail < sizeof(rx) - 1 ? avail : sizeof(rx) - 1;
            int m = uart_read_bytes(s_port, rx + 1, more, 0);
            if (m > 0) {
                n += m;
            }
        }
        for (int i = 0; i < n; i++) {
            char c = (char)rx[i];
            if (c == '\r' || c == '\n') {
                /* CR, LF і CR+LF закінчують рядок. Порожній рядок ігноруємо. */
                if (len == 0 && !overflow) {
                    continue;
                }
                echo("\r\n", 2);
                line[len] = '\0';
                if (overflow) {
                    printf("ERROR: line is longer than %d characters\n", UART_CMD_LINE_MAX);
                } else {
                    uart_cmd_t cmd;
                    if (uart_cmd_parse(line, &cmd)) {
                        ESP_LOGI(TAG, "Команда: \"%s\"", line);
                        s_handler(&cmd);
                    }
                }
                fflush(stdout);
                len = 0;
                overflow = false;
            } else if (c == '\b' || c == 0x7F) {
                if (len > 0) {
                    len--;
                    echo("\b \b", 3);
                }
            } else if (isprint((unsigned char)c)) {
                if (len < UART_CMD_LINE_MAX) {
                    line[len++] = c;
                    echo(&c, 1);
                } else {
                    overflow = true;
                }
            }
        }
    }
}

esp_err_t uart_cmd_start(uart_port_t port, int baud, uart_cmd_handler_t handler)
{
    if (s_handler) {
        return ESP_ERR_INVALID_STATE;
    }
    s_port = port;
    s_handler = handler;

    /* Піни не змінюємо: для UART0 це піни консолі (USB-UART міст на платі) */
    const uart_config_t cfg = {
        .baud_rate = baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    /* Консоль могла ще не передати попередні рядки. Встановлення драйвера очищає
     * FIFO, тому спочатку чекаємо кінця передачі, щоб не обрізати лог. */
    fflush(stdout);
    uart_wait_tx_idle_polling(port);
    ESP_RETURN_ON_ERROR(uart_driver_install(port, RX_BUF_SIZE, 0, 0, NULL, 0), TAG, "driver");
    ESP_RETURN_ON_ERROR(uart_param_config(port, &cfg), TAG, "config");

#ifdef CONFIG_ESP_CONSOLE_UART_NUM
    /* Консоль на тому самому UART: printf і ESP_LOG тепер теж ідуть через драйвер */
    if (port == CONFIG_ESP_CONSOLE_UART_NUM) {
        uart_vfs_dev_use_driver(port);
    }
#endif

    if (xTaskCreate(uart_cmd_task, "uart_cmd", TASK_STACK, NULL, TASK_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "UART%d, %d бод. Введіть HELP", (int)port, baud);
    return ESP_OK;
}
