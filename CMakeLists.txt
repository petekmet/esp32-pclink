cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
include(cmake/pclink_ng.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(esp32-pclink)

# The "atari" partition: a FAT image with the pclink-ng handler and menu,
# flashed together with the app by `idf.py flash`.
pclink_ng_files(atari_dir)
fatfs_create_spiflash_image(atari "${atari_dir}" FLASH_IN_PROJECT)
