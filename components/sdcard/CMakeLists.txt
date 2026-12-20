idf_component_register(SRCS "sdcard.c"
                       INCLUDE_DIRS "include"
                       REQUIRES fatfs esp_driver_gpio fatvol
                       PRIV_REQUIRES sdmmc esp_driver_sdspi esp_driver_spi esp_timer)
