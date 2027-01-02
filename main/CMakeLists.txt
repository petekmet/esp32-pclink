if(CONFIG_PCL_STORAGE_SD)
    set(storage sdcard)
else()
    set(storage usbdisk ufidisk)
endif()

idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES sio pclink ng netwifi fujinet webui nvs_flash oled status ${storage} esp_driver_gpio)
