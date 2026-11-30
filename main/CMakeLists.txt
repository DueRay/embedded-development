# Select the source file with app_main
set(MAIN_SRC "main.c")

idf_component_register(SRCS "${MAIN_SRC}"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_i2c esp_lcd esp_timer log freertos)
