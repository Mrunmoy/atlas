# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
#
# Portable SD card protocol (Atlas-bound). No HAL, no kernel, no MMIO.

add_library(elysium_sd STATIC
    src/csd.cpp
    src/card_protocol.cpp
    src/spi_card_protocol.cpp
)

add_library(elysium::sd ALIAS elysium_sd)

target_include_directories(elysium_sd PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/inc
)

target_compile_features(elysium_sd PUBLIC cxx_std_20)

target_compile_options(elysium_sd PRIVATE
    -fno-exceptions
    -fno-rtti
    -fno-unwind-tables
)
