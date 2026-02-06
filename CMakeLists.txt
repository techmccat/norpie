cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD weact_studio_rp2350b_core)

# initialize the SDK based on PICO_SDK_PATH
# note: this must happen before project()
include(pico_sdk_import.cmake)

project(norpie)

# initialize the Raspberry Pi Pico SDK
pico_sdk_init()

# rest of your project
add_executable(norpie
  nor/norpie.c
)

target_link_libraries(norpie pico_stdlib hardware_pwm)
pico_enable_stdio_usb(norpie 1) # CDC-ACM stdio for USB comms
pico_add_extra_outputs(norpie)
