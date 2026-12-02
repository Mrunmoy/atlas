# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

add_executable(sd_protocol_tests
    test_csd.cpp
    test_card_protocol.cpp
    mock_sd_host_controller.cpp
)

target_include_directories(sd_protocol_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/storage/sd/inc
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(sd_protocol_tests PRIVATE
    elysium::sd
    GTest::gtest_main
)

gtest_discover_tests(sd_protocol_tests)
