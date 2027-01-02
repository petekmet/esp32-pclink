idf_component_register(SRCS "fujinet.c"
                       INCLUDE_DIRS "include"
                       REQUIRES sio
                       PRIV_REQUIRES netwifi status)
