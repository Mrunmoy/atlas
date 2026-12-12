# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

if(CONFIG_ATLAS)
    zephyr_include_directories(
        ../src/core/include
        ../src/block/include
        ../src/sim/include
        ../src/partition/include
        ../src/sd/include
        ../src/fs/common/include
        ../src/fs/littlefs/include
        ../src/fs/fat/include
        ../src/fs/hfsplus/include
        ../src/fs/exfat/include
        ../src/fs/ext/include
        ../src/observability/include
        ../src/cache/include
        ../src/vfs/include
        ../src/scheduler/include
        ../src/api/include
        ../src/adapters/include
    )

    if(CONFIG_ATLAS_MMC)
        zephyr_include_directories(../src/mmc/include)
    endif()

    if(CONFIG_ATLAS_NVME)
        zephyr_include_directories(../src/nvme/include)
    endif()

    if(CONFIG_ATLAS_FS_LITTLEFS)
        zephyr_include_directories(../vendor/littlefs)
        zephyr_compile_definitions(
            LFS_NO_MALLOC
            LFS_NO_DEBUG
            LFS_NO_WARN
            LFS_NO_ERROR
            LFS_NO_ASSERT
            LFS_NAME_MAX=63
        )
    endif()

    if(CONFIG_ATLAS_FS_HFSPLUS)
        zephyr_include_directories(
            ../vendor/lzfse
            ../vendor/miniz
        )
    endif()

    zephyr_compile_definitions(
        ATLAS_PROFILE_STRICT=1
        ATLAS_ALLOW_HEAP=0
    )

    zephyr_library_named(atlas)

    zephyr_library_compile_options(
        $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
        -ffunction-sections
        -fdata-sections
    )

    zephyr_library_sources(
        ../src/core/crc.cpp
        ../src/partition/mbr.cpp
        ../src/partition/gpt.cpp
    )

    if(CONFIG_ATLAS_SD)
        zephyr_library_sources(
            ../src/sd/csd.cpp
            ../src/sd/card_protocol.cpp
            ../src/sd/spi_card_protocol.cpp
        )
    endif()

    if(CONFIG_ATLAS_MMC)
        zephyr_library_sources(
            ../src/mmc/emmc_protocol.cpp
        )
    endif()

    if(CONFIG_ATLAS_NVME)
        zephyr_library_sources(
            ../src/nvme/nvme_controller.cpp
        )
    endif()

    if(CONFIG_ATLAS_FS_LITTLEFS)
        zephyr_library_sources(
            ../src/fs/littlefs/littlefs_volume.cpp
            ../vendor/littlefs/lfs.c
            ../vendor/littlefs/lfs_util.c
        )
    endif()

    if(CONFIG_ATLAS_FS_FAT)
        zephyr_library_sources(
            ../src/fs/fat/fat_volume.cpp
        )
    endif()

    if(CONFIG_ATLAS_FS_EXFAT)
        zephyr_library_sources(
            ../src/fs/exfat/exfat_volume.cpp
        )
    endif()

    if(CONFIG_ATLAS_FS_EXT)
        zephyr_library_sources(
            ../src/fs/ext/ext_volume.cpp
        )
    endif()

    if(CONFIG_ATLAS_FS_HFSPLUS)
        zephyr_library_sources(
            ../src/fs/hfsplus/allocation.cpp
            ../src/fs/hfsplus/attributes.cpp
            ../src/fs/hfsplus/b_tree.cpp
            ../src/fs/hfsplus/block_io.cpp
            ../src/fs/hfsplus/catalog.cpp
            ../src/fs/hfsplus/decmpfs.cpp
            ../src/fs/hfsplus/extents.cpp
            ../src/fs/hfsplus/fsck.cpp
            ../src/fs/hfsplus/hfs_plus_volume.cpp
            ../src/fs/hfsplus/hfsplus_backend.cpp
            ../src/fs/hfsplus/hot_files.cpp
            ../src/fs/hfsplus/journal.cpp
            ../src/fs/hfsplus/mac_time.cpp
            ../src/fs/hfsplus/unicode.cpp
            ../vendor/lzfse/lzfse_decode_base.c
            ../vendor/lzfse/lzfse_fse.c
            ../vendor/lzfse/lzvn_decode_base.c
            ../vendor/lzfse/atlas_lzfse_inflate.c
            ../vendor/lzfse/atlas_lzvn_inflate.c
            ../vendor/miniz/atlas_zlib_inflate.c
        )
        set_source_files_properties(
            ../vendor/miniz/atlas_zlib_inflate.c
            PROPERTIES COMPILE_DEFINITIONS
            "MINIZ_NO_ZLIB_APIS;MINIZ_NO_MALLOC"
        )
    endif()
endif()
