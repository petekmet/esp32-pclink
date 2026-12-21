# The pclink-ng handler files that go into the "atari" FAT partition.
#
# They are built and released by https://github.com/petekmet/pclink-ng (MADS,
# GitHub Actions). This file pins one release; the build downloads its files
# once, checks them against the hashes below and keeps them in
# .cache/pclink-ng/<version>/, so later builds work offline.
#
# To use a local handler build instead (while working on pclink-ng):
#   idf.py -DPCLINK_NG_DIR=/path/to/pclink-ng/handler/build build
# or set the PCLINK_NG_DIR environment variable. -DPCLINK_NG_DIR stays in the
# CMake cache; `idf.py -DPCLINK_NG_DIR= reconfigure` goes back to the release.
#
# To move to a new release: change PCLINK_NG_VERSION, and the hashes from that
# release's SHA256SUMS.

set(PCLINK_NG_VERSION "v0.1.0")
set(PCLINK_NG_FILES hng.boot menu.xex)
set(PCLINK_NG_SHA256_hng.boot "ca5b3f5ca5ab5c8ddadc815bc59662bca7119319a5983e8e588d4b691bb20552")
set(PCLINK_NG_SHA256_menu.xex "f01b5f8754158332003f63898fcd1e54820c717d9f66676b68f30e788bfb41ad")
set(PCLINK_NG_URL "https://github.com/petekmet/pclink-ng/releases/download/${PCLINK_NG_VERSION}")

# Sets out_dir to a folder holding exactly the files for the partition.
function(pclink_ng_files out_dir)
    if(NOT PCLINK_NG_DIR AND DEFINED ENV{PCLINK_NG_DIR})
        set(PCLINK_NG_DIR "$ENV{PCLINK_NG_DIR}")
    endif()

    set(image_dir "${CMAKE_BINARY_DIR}/atari_fat")
    file(REMOVE_RECURSE "${image_dir}")
    file(MAKE_DIRECTORY "${image_dir}")

    if(PCLINK_NG_DIR)
        message(STATUS "pclink-ng: local files from ${PCLINK_NG_DIR}")
        foreach(name ${PCLINK_NG_FILES})
            if(NOT EXISTS "${PCLINK_NG_DIR}/${name}")
                message(FATAL_ERROR "pclink-ng: ${PCLINK_NG_DIR}/${name} not found")
            endif()
            file(COPY "${PCLINK_NG_DIR}/${name}" DESTINATION "${image_dir}")
            # Rebuild the image when a local file changes.
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PCLINK_NG_DIR}/${name}")
        endforeach()
        set(${out_dir} "${image_dir}" PARENT_SCOPE)
        return()
    endif()

    set(cache "${CMAKE_SOURCE_DIR}/.cache/pclink-ng/${PCLINK_NG_VERSION}")
    foreach(name ${PCLINK_NG_FILES})
        set(file "${cache}/${name}")
        set(hash "${PCLINK_NG_SHA256_${name}}")
        if(EXISTS "${file}")
            file(SHA256 "${file}" have)
            if(NOT have STREQUAL hash)
                message(STATUS "pclink-ng: cached ${name} has the wrong hash, downloading again")
                file(REMOVE "${file}")
            endif()
        endif()
        if(NOT EXISTS "${file}")
            message(STATUS "pclink-ng: downloading ${name} ${PCLINK_NG_VERSION}")
            file(DOWNLOAD "${PCLINK_NG_URL}/${name}" "${file}.part" STATUS status TLS_VERIFY ON)
            list(GET status 0 code)
            list(GET status 1 msg)
            if(code EQUAL 0)
                file(SHA256 "${file}.part" have)
                if(NOT have STREQUAL hash)
                    set(code 1)
                    set(msg "SHA-256 is ${have}, cmake/pclink_ng.cmake pins ${hash}")
                endif()
            endif()
            if(NOT code EQUAL 0)
                file(REMOVE "${file}.part")
                message(FATAL_ERROR "pclink-ng: ${PCLINK_NG_URL}/${name}: ${msg}\n"
                        "To build with local files: idf.py -DPCLINK_NG_DIR=<folder with hng.boot and menu.xex> build")
            endif()
            file(RENAME "${file}.part" "${file}")
        endif()
        file(COPY "${file}" DESTINATION "${image_dir}")
    endforeach()
    message(STATUS "pclink-ng: ${PCLINK_NG_VERSION} from ${cache}")
    set(${out_dir} "${image_dir}" PARENT_SCOPE)
endfunction()
