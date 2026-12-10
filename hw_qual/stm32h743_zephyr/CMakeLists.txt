# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(atlas_stm32h743_zephyr_qual LANGUAGES C CXX)

set(HEPHAESTUS_ROOT "/home/mrumoy/sandbox/cpp/hephaestus"
    CACHE PATH "Path to read-only Hephaestus repository for STM32H743 SDMMC1 + D-cache drivers")

target_sources(app PRIVATE
    src/main.cpp
)

target_compile_options(app PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
    -Wall
    -Wextra
    -Wshadow
    -Werror
)

if(NOT CONFIG_ARCH_POSIX)
    if(NOT EXISTS "${HEPHAESTUS_ROOT}/src/drivers/sd/stm32_sdmmc_h7.cpp")
        message(FATAL_ERROR "HEPHAESTUS_ROOT (${HEPHAESTUS_ROOT}) does not contain stm32_sdmmc_h7.cpp")
    endif()

    target_include_directories(app PRIVATE
        "${HEPHAESTUS_ROOT}/include"
    )

    # Compile Hephaestus STM32H743 SDMMC1+IDMA and Cortex-M7 D-cache maintenance drivers read-only
    target_sources(app PRIVATE
        "${HEPHAESTUS_ROOT}/src/core/mmio_bus.cpp"
        "${HEPHAESTUS_ROOT}/src/core/platform_env.cpp"
        "${HEPHAESTUS_ROOT}/src/drivers/sd/stm32_sdmmc_h7.cpp"
        "${HEPHAESTUS_ROOT}/src/drivers/core/cache.cpp"
    )

    set_source_files_properties(
        "${HEPHAESTUS_ROOT}/src/core/mmio_bus.cpp"
        "${HEPHAESTUS_ROOT}/src/core/platform_env.cpp"
        "${HEPHAESTUS_ROOT}/src/drivers/sd/stm32_sdmmc_h7.cpp"
        "${HEPHAESTUS_ROOT}/src/drivers/core/cache.cpp"
        PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti"
    )
endif()
