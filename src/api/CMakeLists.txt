# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

atlas_add_module(atlas_api
    ALIAS atlas::api
    INTERFACE
    PUBLIC_DEPS
        atlas::vfs
        atlas::core
)

# Optional Standard/Hybrid libc/Newlib syscall bridge (not linked into Strict-only binaries)
add_library(atlas_compat_syscalls STATIC newlib_syscalls.cpp)
add_library(atlas::compat_syscalls ALIAS atlas_compat_syscalls)
target_include_directories(atlas_compat_syscalls PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(atlas_compat_syscalls PUBLIC atlas::vfs atlas::core)
target_compile_options(atlas_compat_syscalls PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Werror)
set_target_properties(atlas_compat_syscalls PROPERTIES EXPORT_NAME compat_syscalls)
set_property(GLOBAL APPEND PROPERTY ATLAS_INSTALL_TARGETS atlas_compat_syscalls)

string(TOUPPER "${ATLAS_PROFILE}" _atlas_profile_upper)
if(_atlas_profile_upper STREQUAL "STANDARD")
    target_compile_definitions(atlas_api INTERFACE ATLAS_PROFILE_STANDARD=1 ATLAS_ALLOW_HEAP=1)
    target_link_libraries(atlas_api INTERFACE atlas::compat_syscalls)
elseif(_atlas_profile_upper STREQUAL "HYBRID")
    target_compile_definitions(atlas_api INTERFACE ATLAS_PROFILE_HYBRID=1 ATLAS_ALLOW_HEAP=1)
    target_link_libraries(atlas_api INTERFACE atlas::compat_syscalls)
else()
    target_compile_definitions(atlas_api INTERFACE ATLAS_PROFILE_STRICT=1 ATLAS_ALLOW_HEAP=0)
endif()

atlas_add_tests(api)
