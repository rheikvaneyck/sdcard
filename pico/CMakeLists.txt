# Lesson 17: the same sd.c and fat16.c, built for the Raspberry Pi Pico.
#   export PICO_SDK_PATH=~/pico/pico-sdk
#   cmake -S . -B build && cmake --build build -j4      -> build/sdpico.uf2
cmake_minimum_required(VERSION 3.13)
include(pico_sdk_import.cmake)            # copied from $PICO_SDK_PATH/external
project(sdpico C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()

add_executable(sdpico
    main_pico.c
    hal_pico.c
    ../src/sd.c                           # unchanged from the Pi
    ../src/fat16.c                        # unchanged from the Pi
    ../src/logbuf.c                       # lesson 19
)
target_include_directories(sdpico PRIVATE ../src)

# The "microcontroller profile" from lesson 16
target_compile_definitions(sdpico PRIVATE FAT16_NAME_MAX=128 FAT16_IO_SECTORS=8)

# Warnings for OUR files only (the SDK's own sources are compiled into the target too)
set_source_files_properties(main_pico.c hal_pico.c ../src/sd.c ../src/fat16.c ../src/logbuf.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")

target_link_libraries(sdpico pico_stdlib pico_multicore hardware_spi hardware_adc)
pico_enable_stdio_usb(sdpico 1)           # printf -> USB serial (/dev/ttyACM0 on the Pi)
pico_enable_stdio_uart(sdpico 0)
pico_add_extra_outputs(sdpico)            # .uf2, .bin, .map, ...
