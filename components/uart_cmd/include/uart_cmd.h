// Розбір текстових команд UART. Головний цикл викликає uart_cmd_poll(): функція бере
// байти, які вже прийшли, без очікування, збирає рядок (кінець рядка CR або LF),
// повертає символи назад (ехо) і розбирає команду.
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "driver/uart.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UART_CMD_LINE_MAX  64

typedef enum {
    UART_CMD_HELP,      // HELP
    UART_CMD_GET,       // GET
    UART_CMD_SET,       // SET 2026-11-30 14:00:00
    UART_CMD_DUMP,      // DUMP
    UART_CMD_CLEAR,     // CLEAR
    UART_CMD_INVALID,   // невідома команда або неправильні аргументи
} uart_cmd_type_t;

typedef struct {
    int year, month, day, hour, min, sec;
} uart_cmd_datetime_t;

typedef struct {
    uart_cmd_type_t type;
    uart_cmd_datetime_t dt;     // тільки для UART_CMD_SET
    const char *error;          // пояснення для UART_CMD_INVALID
} uart_cmd_t;

// Розбирає один рядок. Регістр літер команди не має значення.
// Повертає false для порожнього рядка.
bool uart_cmd_parse(const char *line, uart_cmd_t *out);

// Встановлює драйвер UART
esp_err_t uart_cmd_init(uart_port_t port, int baud);

// Читає прийняті байти, не чекає. Повертає true, коли рядок завершено і команда в *out.
// За один виклик повертає не більше однієї команди.
bool uart_cmd_poll(uart_cmd_t *out);

// Вільне місце в буфері передачі, байт. Довгий вивід (DUMP) пишемо частинами,
// щоб printf не чекав і головний цикл не зупинявся.
size_t uart_cmd_tx_free(void);

// Текст довідки для команди HELP
const char *uart_cmd_help_text(void);

#ifdef __cplusplus
}
#endif
