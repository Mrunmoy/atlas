# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

# Filesystem tests
# FAT driver (mock block device), LittleFS driver, registry, SDIO adapter,
# and CrashDumpStorage (mock SDIO).

set(LITTLEFS_SOURCES
    ${CMAKE_SOURCE_DIR}/vendor/littlefs/lfs.c
    ${CMAKE_SOURCE_DIR}/vendor/littlefs/lfs_util.c
)

set_source_files_properties(
    ${LITTLEFS_SOURCES}
    PROPERTIES
        LANGUAGE C
        COMPILE_FLAGS "-w"
)

# FAT driver tests -- uses MockBlockDevice (in-memory sector storage)
add_executable(fs_fat_tests
    fat_test.cpp
    mock_block_device.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/fat.cpp
)

target_include_directories(fs_fat_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_fat_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_fat_tests)

# MBR / superfloppy FAT partition locator
add_executable(fs_mbr_tests
    mbr_test.cpp
    mock_block_device.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/mbr.cpp
)

target_include_directories(fs_mbr_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_mbr_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_mbr_tests)

# LittleFS + registry tests -- mock block device, static littlefs buffers
add_executable(fs_littlefs_tests
    little_fs_test.cpp
    file_system_registry_test.cpp
    mock_block_device.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/file_system.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/fat.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/fat_volume.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/little_fs.cpp
    ${LITTLEFS_SOURCES}
)

target_include_directories(fs_littlefs_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/vendor/littlefs
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_definitions(fs_littlefs_tests PRIVATE
    LFS_NO_MALLOC
    LFS_NO_DEBUG
    LFS_NO_WARN
    LFS_NO_ERROR
    LFS_NO_ASSERT
    LFS_NAME_MAX=63
)

target_link_libraries(fs_littlefs_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_littlefs_tests)

# SDIO block-device adapter tests -- uses mock SDIO.
add_executable(fs_diskio_sdio_tests
    diskio_sdio_test.cpp
    mock_sdio_for_fs.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_clock_us.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/diskio_sdio.cpp
)

target_include_directories(fs_diskio_sdio_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_diskio_sdio_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_diskio_sdio_tests)

# SPI SD block-device adapter tests -- uses mock SdSpi from test/hal.
add_executable(fs_diskio_spi_tests
    diskio_spi_test.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_sd_spi.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/diskio_spi.cpp
)

target_include_directories(fs_diskio_spi_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_SOURCE_DIR}/test/hal
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_diskio_spi_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_diskio_spi_tests)

add_executable(fs_diskio_usb_tests
    diskio_usb_test.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_usb_host.cpp
    ${CMAKE_SOURCE_DIR}/hal/src/usb_msc.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/diskio_usb.cpp
)

target_include_directories(fs_diskio_usb_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_SOURCE_DIR}/test/hal
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_diskio_usb_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_diskio_usb_tests)

# GPT protective map for HFS+ macOS interop
add_executable(fs_gpt_tests
    gpt_test.cpp
    mock_block_device.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/gpt.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/hfsplus/mac_time.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_rtc.cpp
)

target_include_directories(fs_gpt_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_SOURCE_DIR}/test/hal
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_gpt_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_gpt_tests)

# CrashDumpStorage tests -- uses mock SDIO (links mock_sdio_for_fs.cpp)
add_executable(fs_crashdump_tests
    crash_dump_storage_test.cpp
    mock_sdio_for_fs.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/crash_dump_storage.cpp
)

target_include_directories(fs_crashdump_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_crashdump_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_crashdump_tests)

add_executable(fs_powercut_tests
    power_cut_test.cpp
    mock_sdio_for_fs.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/power_cut.cpp
)

target_include_directories(fs_powercut_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_powercut_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_powercut_tests)

file(GLOB HFSPLUS_SOURCES ${CMAKE_SOURCE_DIR}/fs/src/hfsplus/*.cpp)

set(LZFSE_DECODE_SOURCES
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/MsosLzvnInflate.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/MsosLzfseInflate.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/lzvn_decode_base.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/lzfse_decode_base.c
    ${CMAKE_SOURCE_DIR}/vendor/lzfse/lzfse_fse.c
)

add_executable(fs_hfsplus_tests
    hfsplus/endian_test.cpp
    hfsplus/volume_header_test.cpp
    hfsplus/block_io_test.cpp
    hfsplus/b_tree_test.cpp
    hfsplus/catalog_test.cpp
    hfsplus/extents_test.cpp
    hfsplus/attributes_test.cpp
    hfsplus/decmpfs_acl_test.cpp
    hfsplus/tn1150_conformance_test.cpp
    hfsplus/links_perms_test.cpp
    hfsplus/allocation_test.cpp
    hfsplus/journal_test.cpp
    hfsplus/unicode_test.cpp
    hfsplus/mac_time_test.cpp
    hfsplus/hfs_plus_volume_test.cpp
    hfsplus/volume_ops_adapter_test.cpp
    latency_test.cpp
    mock_block_device.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_clock_us.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_rtc.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/file_system.cpp
    ${CMAKE_SOURCE_DIR}/vendor/miniz/MsosZlibInflate.c
    ${LZFSE_DECODE_SOURCES}
    ${HFSPLUS_SOURCES}
)

target_include_directories(fs_hfsplus_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_SOURCE_DIR}/test/hal
    ${CMAKE_SOURCE_DIR}/vendor/miniz
    ${CMAKE_SOURCE_DIR}/vendor/lzfse
    ${CMAKE_CURRENT_SOURCE_DIR}
)

set_source_files_properties(
    ${CMAKE_SOURCE_DIR}/vendor/miniz/MsosZlibInflate.c
    ${LZFSE_DECODE_SOURCES}
    PROPERTIES
        LANGUAGE C
        COMPILE_FLAGS "-w -DNDEBUG"
)

target_link_libraries(fs_hfsplus_tests PRIVATE
    GTest::gtest_main
)

target_link_options(fs_hfsplus_tests PRIVATE
    "LINKER:--undefined=msos_fs_register_hfsplus"
)

gtest_discover_tests(fs_hfsplus_tests)

# fs-cli suite logic (runSmoke/runHyperIo/runSoak/etc) against a real
# HfsPlusVolume-backed VolumeOps -- previously (P3-5) had zero host coverage,
# reachable only on physical target hardware.
add_executable(fs_cli_suites_tests
    fs_cli_suites_test.cpp
    mock_block_device.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_clock_us.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/mock_rtc.cpp
    ${CMAKE_SOURCE_DIR}/app/fs-cli/fs_cli_suites.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/file_system.cpp
    ${CMAKE_SOURCE_DIR}/vendor/miniz/MsosZlibInflate.c
    ${LZFSE_DECODE_SOURCES}
    ${HFSPLUS_SOURCES}
)

target_include_directories(fs_cli_suites_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/hal/inc
    ${CMAKE_SOURCE_DIR}/common/inc
    ${CMAKE_SOURCE_DIR}/test/hal
    ${CMAKE_SOURCE_DIR}/app/fs-cli
    ${CMAKE_SOURCE_DIR}/vendor/miniz
    ${CMAKE_SOURCE_DIR}/vendor/lzfse
    ${CMAKE_CURRENT_SOURCE_DIR}
)

set_source_files_properties(
    ${CMAKE_SOURCE_DIR}/vendor/miniz/MsosZlibInflate.c
    ${LZFSE_DECODE_SOURCES}
    PROPERTIES
        LANGUAGE C
        COMPILE_FLAGS "-w -DNDEBUG"
)

target_link_libraries(fs_cli_suites_tests PRIVATE
    GTest::gtest_main
)

target_link_options(fs_cli_suites_tests PRIVATE
    "LINKER:--undefined=msos_fs_register_hfsplus"
)

gtest_discover_tests(fs_cli_suites_tests)

# FS CLI argv tokenizer (no HAL) — shared with app/fs-cli
add_executable(fs_cli_tests
    fs_cli_parse_test.cpp
    ${CMAKE_SOURCE_DIR}/app/fs-cli/fs_cli_parse.cpp
)

target_include_directories(fs_cli_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/fs/inc
    ${CMAKE_SOURCE_DIR}/app/fs-cli
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fs_cli_tests PRIVATE
    GTest::gtest_main
)

gtest_discover_tests(fs_cli_tests)
