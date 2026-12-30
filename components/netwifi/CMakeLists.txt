idf_component_register(SRCS "netwifi.c" "wificonf.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_wifi esp_netif esp_event esp_timer lwip nvs_flash)
