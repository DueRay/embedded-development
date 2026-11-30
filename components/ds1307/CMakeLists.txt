idf_component_register(SRCS "ds1307.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES i2c_bus)
