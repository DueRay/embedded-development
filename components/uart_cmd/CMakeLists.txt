idf_component_register(SRCS "uart_cmd.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_driver_uart
                       PRIV_REQUIRES freertos log vfs)
