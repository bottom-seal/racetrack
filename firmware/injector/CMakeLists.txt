# racetrack-injector firmware for the Raspberry Pi Debug Probe (RP2040). Build steps: top of main.c.
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.13)

if(NOT DEFINED ENV{PICO_SDK_PATH})
    message(FATAL_ERROR "Set PICO_SDK_PATH to a Pico SDK 2.x checkout")
endif()

# SDK 2.1.1 has no debug_probe board header. The Debug Probe is an RP2040 with 2 MB QSPI flash like
# the Pico, and this firmware sets its pins explicitly, so the pico board definition fits.
set(PICO_BOARD pico CACHE STRING "Board type")

# The SDK's own import helper, used in place instead of a copy in this directory.
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(racetrack_injector C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()

add_executable(racetrack_injector main.c)
pico_generate_pio_header(racetrack_injector ${CMAKE_CURRENT_LIST_DIR}/injector.pio)
target_link_libraries(racetrack_injector pico_stdlib hardware_pio hardware_clocks)

# Commands over USB CDC only; the probe's UART pins are the marker/inject pins.
# The SDK's default 1200-baud reset to BOOTSEL stays on (PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE).
pico_enable_stdio_usb(racetrack_injector 1)
pico_enable_stdio_uart(racetrack_injector 0)
# Serve the port even if the host opens it without raising DTR (the SDK otherwise stays silent
# until DTR is set). Not yet checked whether QNX devc-serusb raises DTR.
target_compile_definitions(racetrack_injector PRIVATE PICO_STDIO_USB_CONNECTION_WITHOUT_DTR=1)

pico_add_extra_outputs(racetrack_injector)
