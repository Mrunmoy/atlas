# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

cmake_minimum_required(VERSION 3.20)

project(atlas_pynq_z2_qual
    VERSION 0.1.0
    DESCRIPTION "Atlas bare-metal ARM Cortex-A9 qualification firmware for PYNQ-Z2 (Zynq-7000)"
    LANGUAGES C CXX ASM
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(HEPHAESTUS_DIR "/home/mrumoy/sandbox/cpp/hephaestus" CACHE PATH "Path to Hephaestus repository root")
set(ATLAS_ENDURANCE_SECONDS 15 CACHE STRING "Endurance loop duration in seconds (15 for smoke, 28800 for 8h)")
set(ATLAS_HW_ALLOW_SD_WRITE 0 CACHE STRING "Set to 1 to explicitly enable physical SD writes (default 0 = read-only safe)")

if(NOT EXISTS "${HEPHAESTUS_DIR}/hw_tests/startup/zynq7000/linker.ld")
    message(FATAL_ERROR "Hephaestus Zynq-7000 startup files not found under HEPHAESTUS_DIR='${HEPHAESTUS_DIR}'")
endif()

find_package(atlas REQUIRED)
find_package(hephaestus REQUIRED)

set(_zynq_startup "${HEPHAESTUS_DIR}/hw_tests/startup/zynq7000")
set(_zynq_linker "${_zynq_startup}/linker.ld")

add_executable(atlas_pynq_qual
    main.cpp
    "${_zynq_startup}/startup.s"
    "${_zynq_startup}/system_init.cpp"
    "${_zynq_startup}/board_pynq_z2.cpp"
)

set_target_properties(atlas_pynq_qual PROPERTIES
    SUFFIX ".elf"
    LINK_DEPENDS "${_zynq_linker}"
)

target_compile_definitions(atlas_pynq_qual PRIVATE
    ATLAS_ENDURANCE_SECONDS=${ATLAS_ENDURANCE_SECONDS}
    ATLAS_HW_ALLOW_SD_WRITE=${ATLAS_HW_ALLOW_SD_WRITE}
)

target_compile_options(atlas_pynq_qual PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-O2>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-unwind-tables>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>
)

set_source_files_properties(main.cpp PROPERTIES
    COMPILE_OPTIONS "-Wall;-Wextra;-Wpedantic;-Wconversion;-Wsign-conversion;-Wshadow;-Werror"
)

target_link_libraries(atlas_pynq_qual PRIVATE
    atlas::core
    atlas::block
    atlas::sim
    atlas::partition
    atlas::littlefs
    atlas::fat
    atlas::exfat
    atlas::hfsplus
    atlas::ext
    atlas::vfs
    atlas::cache
    atlas::observability
    hephaestus::hal
    hephaestus::drivers
)

target_link_options(atlas_pynq_qual PRIVATE
    "-T${_zynq_linker}"
    -Wl,--gc-sections
    -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/atlas_pynq_qual.map
    --specs=nosys.specs
    --specs=nano.specs
    -nostartfiles
)

if(CMAKE_OBJCOPY)
    add_custom_command(TARGET atlas_pynq_qual POST_BUILD
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:atlas_pynq_qual>
                ${CMAKE_CURRENT_BINARY_DIR}/atlas_pynq_qual.bin
        COMMAND ${CMAKE_OBJCOPY} -O ihex $<TARGET_FILE:atlas_pynq_qual>
                ${CMAKE_CURRENT_BINARY_DIR}/atlas_pynq_qual.hex
        COMMENT "Generating atlas_pynq_qual.bin and atlas_pynq_qual.hex"
    )
endif()

if(CMAKE_SIZE)
    add_custom_command(TARGET atlas_pynq_qual POST_BUILD
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:atlas_pynq_qual>
        COMMENT "Reporting atlas_pynq_qual.elf footprint"
    )
endif()
