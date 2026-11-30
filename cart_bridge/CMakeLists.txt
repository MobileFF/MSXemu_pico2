cmake_minimum_required(VERSION 3.13)

# cart_bridge — MSX ROM cartridge reader firmware for a second Raspberry Pi
# Pico 2, wired to a KZ80-MSXCTRG slot board. See ../doc/cart_bridge.md.

if(NOT DEFINED PICO_BOARD)
    set(PICO_BOARD pico2)
endif()

include(pico_sdk_import.cmake)

project(cart_bridge C CXX ASM)
set(CMAKE_C_STANDARD 11)

pico_sdk_init()

add_executable(cart_bridge
    src/main.c
    src/bus.c
    src/dump.c
    src/link.c
    src/crc32.c
)

target_compile_options(cart_bridge PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)

target_link_libraries(cart_bridge
    pico_stdlib
    hardware_gpio
    hardware_pwm
    hardware_uart
    hardware_clocks
)

# USB CDC is the PC link (plan 1); UART1 (GP20/GP21) is the emulator link
# (plan 2) and is driven directly, not through stdio.
pico_enable_stdio_usb(cart_bridge 1)
pico_enable_stdio_uart(cart_bridge 0)

pico_add_extra_outputs(cart_bridge)
