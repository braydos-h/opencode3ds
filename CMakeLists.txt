cmake_minimum_required(VERSION 3.21)
project(opencode3ds VERSION 0.3.0 LANGUAGES C CXX)

if(NOT NINTENDO_3DS OR NOT COMMAND ctr_create_3dsx)
    message(FATAL_ERROR "Configure with the devkitPro toolchain: -DCMAKE_TOOLCHAIN_FILE=$ENV{DEVKITPRO}/cmake/3DS.cmake")
endif()

find_path(CURL_INCLUDE_DIR NAMES curl/curl.h REQUIRED)
find_library(CURL_LIBRARY NAMES curl REQUIRED)
find_library(MBEDTLS_LIBRARY NAMES mbedtls REQUIRED)
find_library(MBEDX509_LIBRARY NAMES mbedx509 REQUIRED)
find_library(MBEDCRYPTO_LIBRARY NAMES mbedcrypto REQUIRED)
find_library(ZLIB_LIBRARY NAMES z REQUIRED)

add_executable(opencode3ds
    source/main.cpp
    source/network.cpp
    source/opencode.cpp
    source/qr_scan.cpp
    source/remote_api.cpp
    source/remote_client.cpp
    source/screen.cpp
    source/workspace.cpp
    third_party/quirc/decode.c
    third_party/quirc/identify.c
    third_party/quirc/quirc.c
    third_party/quirc/version_db.c
)
target_compile_features(opencode3ds PRIVATE c_std_99 cxx_std_17)
target_compile_definitions(opencode3ds PRIVATE CURL_STATICLIB OPENCODE_VERSION="${PROJECT_VERSION}")
target_compile_options(opencode3ds PRIVATE
    -ffunction-sections -fdata-sections
    "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic;-Wno-psabi>"
)
target_include_directories(opencode3ds SYSTEM PRIVATE third_party "${CURL_INCLUDE_DIR}")
target_link_options(opencode3ds PRIVATE -Wl,--gc-sections)
target_link_libraries(opencode3ds PRIVATE
    "${CURL_LIBRARY}" "${MBEDTLS_LIBRARY}" "${MBEDX509_LIBRARY}" "${MBEDCRYPTO_LIBRARY}" "${ZLIB_LIBRARY}" m
)

dkp_add_asset_target(opencode3ds_romfs "${CMAKE_CURRENT_SOURCE_DIR}/romfs")
set(OPENCODE_ASSETS "${CMAKE_CURRENT_SOURCE_DIR}/packaging")
ctr_generate_smdh(OUTPUT opencode3ds.smdh
    NAME "OpenCode 3DS"
    DESCRIPTION "Remote OpenCode client and local agent for Nintendo 3DS"
    AUTHOR "OpenCode 3DS contributors"
    ICON "${OPENCODE_ASSETS}/icon.png"
)
ctr_create_3dsx(opencode3ds SMDH opencode3ds.smdh ROMFS opencode3ds_romfs)

option(OPENCODE_BUILD_CIA "Package the app for installation on the 3DS HOME Menu" OFF)
if(OPENCODE_BUILD_CIA)
    find_program(OPENCODE_MAKEROM NAMES makerom REQUIRED)
    find_program(OPENCODE_BANNERTOOL NAMES bannertool REQUIRED)
    set(rsf "${CMAKE_CURRENT_BINARY_DIR}/opencode3ds.rsf")
    set(smdh "${CMAKE_CURRENT_BINARY_DIR}/opencode3ds.smdh")
    set(banner "${CMAKE_CURRENT_BINARY_DIR}/opencode3ds.bnr")
    set(cia "${CMAKE_CURRENT_BINARY_DIR}/opencode3ds.cia")
    configure_file("${OPENCODE_ASSETS}/opencode3ds.rsf.in" "${rsf}" @ONLY)

    add_custom_command(OUTPUT "${banner}"
        COMMAND "${OPENCODE_BANNERTOOL}" makebanner
            -i "${OPENCODE_ASSETS}/banner.png" -a "${OPENCODE_ASSETS}/banner.wav" -o "${banner}"
        DEPENDS "${OPENCODE_ASSETS}/banner.png" "${OPENCODE_ASSETS}/banner.wav" "${OPENCODE_BANNERTOOL}"
        VERBATIM
    )
    add_custom_command(OUTPUT "${cia}"
        COMMAND "${OPENCODE_MAKEROM}" -f cia -o "${cia}" -target t -exefslogo
            -elf "$<TARGET_FILE:opencode3ds>" -rsf "${rsf}" -icon "${smdh}" -banner "${banner}"
        DEPENDS opencode3ds "${rsf}" "${smdh}" "${banner}" "${OPENCODE_MAKEROM}"
            "${CMAKE_CURRENT_SOURCE_DIR}/romfs/cacert.pem"
        VERBATIM
    )
    add_custom_target(opencode3ds_cia ALL DEPENDS "${cia}")
endif()
