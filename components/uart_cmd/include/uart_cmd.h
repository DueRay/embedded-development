// Розбір текстових команд UART. Окрема задача читає рядки (кінець рядка CR або LF),
// повертає символи назад (ехо), розбирає команду і викликає обробник застосунку.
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

// Обробник викликається в задачі uart_cmd
typedef void (*uart_cmd_handler_t)(const uart_cmd_t *cmd);

// Розбирає один рядок. Регістр літер команди не має значення.
// Повертає false для порожнього рядка.
bool uart_cmd_parse(const char *line, uart_cmd_t *out);

// Встановлює драйвер UART і запускає задачу читання команд
esp_err_t uart_cmd_start(uart_port_t port, int baud, uart_cmd_handler_t handler);

// Текст довідки для команди HELP
const char *uart_cmd_help_text(void);

#ifdef __cplusplus
}
#endif
