# FAT filesystem tests
# Two test binaries: one for the FAT driver (mock block device),
# one for CrashDumpStorage (mock SDIO).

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

# SDIO block-device adapter tests -- uses mock SDIO.
add_executable(fs_diskio_sdio_tests
    DiskioSdioTest.cpp
    MockSdioForFs.cpp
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
