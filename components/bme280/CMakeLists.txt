idf_component_register(SRCS "bme280.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES i2c_bus freertos log)
