cmake_minimum_required(VERSION 3.27)

include(pico_sdk_import.cmake)

project(test-bare-metal-pico-webserver)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

set(WIFI_SSID $ENV{WIFI_SSID})
set(WIFI_PASSWORD $ENV{WIFI_PASSWORD})

include(FreeRTOS_Kernel_import.cmake)

add_executable(server server.c ota.c)
target_compile_definitions(server PRIVATE 
    WIFI_SSID=\"${WIFI_SSID}\"
    WIFI_PASSWORD=\"${WIFI_PASSWORD}\"
    NO_SYS=0
    LWIP_SOCKET=0
    PICO_CRT0_IMAGE_TYPE_TBYB=1
    PICO_FLASH_ASSUME_CORE1_SAFE=1
)
target_include_directories(server PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(server
    pico_cyw43_arch_lwip_sys_freertos
    pico_lwip_http
    pico_stdlib
    pico_flash
    hardware_flash
    hardware_watchdog
    FreeRTOS-Kernel-Heap4
    )

# Web pages, compiled into the firmware (lwIP httpd's read-only filesystem)
pico_set_lwip_httpd_content(server PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/html/index.html
    ${CMAKE_CURRENT_LIST_DIR}/html/status.json
    ${CMAKE_CURRENT_LIST_DIR}/html/upload.json
    ${CMAKE_CURRENT_LIST_DIR}/html/busy.json
    ${CMAKE_CURRENT_LIST_DIR}/html/404.html
    )

pico_enable_stdio_usb(server 1)
pico_enable_stdio_uart(server 1)
pico_add_extra_outputs(server)

add_compile_options(-Wall
        -Wno-format          # int != int32_t as far as the compiler is concerned because gcc has int32_t as long int
        -Wno-unused-function # we have some for the docs that aren't called
        )
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    add_compile_options(-Wno-maybe-uninitialized)
endif()

add_custom_target(run
    COMMAND "${CMAKE_BINARY_DIR}/_deps/picotool/picotool" load -u -v -x "${CMAKE_BINARY_DIR}/server.elf"
    DEPENDS server
    USES_TERMINAL
    VERBATIM
)

# Partition table (A/B) for over-the-air updates; flash it once (see README)
add_custom_target(partition_table
    COMMAND picotool partition create
        "${CMAKE_CURRENT_LIST_DIR}/pt.json" "${CMAKE_BINARY_DIR}/pt.uf2"
    DEPENDS server
    BYPRODUCTS "${CMAKE_BINARY_DIR}/pt.uf2"
    VERBATIM
)
