cmake_minimum_required(VERSION 3.13)
set(PICO_BOARD pico2_w)
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)
project(robopico C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()

add_executable(robopico
    main.c config.c web.c mqtt.c sensors.c alarm.c modem.c util.c clock.c cert.c)
target_include_directories(robopico PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_compile_definitions(robopico PRIVATE MBEDTLS_CONFIG_FILE="mbedtls_config.h")
target_compile_options(robopico PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(robopico
    pico_stdlib pico_cyw43_arch_lwip_threadsafe_background pico_lwip_mqtt pico_lwip_sntp pico_lwip_mbedtls pico_mbedtls
    pico_flash hardware_i2c hardware_uart hardware_gpio hardware_watchdog)
pico_enable_stdio_usb(robopico 1)
pico_enable_stdio_uart(robopico 0)
pico_add_extra_outputs(robopico)
