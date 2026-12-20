idf_component_register(SRCS "ng.c" "ngfs.c" "xexfix.c" "ngboot.c"
                       INCLUDE_DIRS "include"
                       REQUIRES sio
                       PRIV_REQUIRES fatvol pclink fatfs nvs_flash status)
