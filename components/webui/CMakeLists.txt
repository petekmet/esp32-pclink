idf_component_register(SRCS "webui.c" "webfs.c" "webota.c"
                       INCLUDE_DIRS "include"
                       EMBED_TXTFILES "www/index.html"
                       EMBED_FILES "www/atari8x8.woff"
                       PRIV_REQUIRES esp_http_server app_update esp_partition esp_timer fatfs vfs
                                     pclink ng netwifi fatvol status mdns)
