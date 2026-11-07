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
    FatTest.cpp
    MockBlockDevice.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/Fat.cpp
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
    MbrTest.cpp
    MockBlockDevice.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/Mbr.cpp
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
    LittleFsTest.cpp
    FileSystemRegistryTest.cpp
    MockBlockDevice.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/FileSystem.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/Fat.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/FatVolume.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/LittleFs.cpp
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
    DiskioSdioTest.cpp
    MockSdioForFs.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockClockUs.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/DiskioSdio.cpp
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
    DiskioSpiTest.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockSdSpi.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/DiskioSpi.cpp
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
    DiskioUsbTest.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockUsbHost.cpp
    ${CMAKE_SOURCE_DIR}/hal/src/UsbMsc.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/DiskioUsb.cpp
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
    GptTest.cpp
    MockBlockDevice.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/Gpt.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/hfsplus/MacTime.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockRtc.cpp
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

# CrashDumpStorage tests -- uses mock SDIO (links MockSdioForFs.cpp)
add_executable(fs_crashdump_tests
    CrashDumpStorageTest.cpp
    MockSdioForFs.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/CrashDumpStorage.cpp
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
    PowerCutTest.cpp
    MockSdioForFs.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/PowerCut.cpp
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
    hfsplus/EndianTest.cpp
    hfsplus/VolumeHeaderTest.cpp
    hfsplus/BlockIoTest.cpp
    hfsplus/BTreeTest.cpp
    hfsplus/CatalogTest.cpp
    hfsplus/ExtentsTest.cpp
    hfsplus/AttributesTest.cpp
    hfsplus/DecmpfsAclTest.cpp
    hfsplus/Tn1150ConformanceTest.cpp
    hfsplus/LinksPermsTest.cpp
    hfsplus/AllocationTest.cpp
    hfsplus/JournalTest.cpp
    hfsplus/UnicodeTest.cpp
    hfsplus/MacTimeTest.cpp
    hfsplus/HfsPlusVolumeTest.cpp
    hfsplus/VolumeOpsAdapterTest.cpp
    LatencyTest.cpp
    MockBlockDevice.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockClockUs.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockRtc.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/FileSystem.cpp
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
    FsCliSuitesTest.cpp
    MockBlockDevice.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockClockUs.cpp
    ${CMAKE_SOURCE_DIR}/test/hal/MockRtc.cpp
    ${CMAKE_SOURCE_DIR}/app/fs-cli/FsCliSuites.cpp
    ${CMAKE_SOURCE_DIR}/fs/src/FileSystem.cpp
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
    FsCliParseTest.cpp
    ${CMAKE_SOURCE_DIR}/app/fs-cli/FsCliParse.cpp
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
