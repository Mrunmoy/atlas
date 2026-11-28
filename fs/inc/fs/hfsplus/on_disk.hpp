// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// HFS+ on-disk constants and packed layout helpers (TN1150 / hfs_format.h).
// Host-endian structs are filled via Endian load/store -- no packed ABI reliance.

#include "fs/hfsplus/endian.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>
#include <cstring>

namespace fs
{
namespace hfsplus
{
static constexpr std::uint16_t k_sig_hfs_plus = 0x482Bu; // 'H+'
static constexpr std::uint16_t k_sig_hfs_x = 0x4858u;    // 'HX'
static constexpr std::uint16_t k_sig_hfs_mdb = 0x4244u;  // 'BD' classic HFS MDB
static constexpr std::uint16_t k_version_hfs_plus = 4;
static constexpr std::uint16_t k_version_hfs_x = 5;
static constexpr std::uint32_t k_mount_version_hfs_j = 0x4846534Au;    // 'HFSJ'
static constexpr std::uint32_t k_mount_version_hfs_plus = 0x31302E30u; // '10.0'

// Classic HFS Master Directory Block (wrapper) field offsets.
static constexpr std::uint32_t k_mdb_sig_offset = 0;
static constexpr std::uint32_t k_mdb_al_blk_siz_offset = 0x14;
static constexpr std::uint32_t k_mdb_al_bl_st_offset = 0x1C;
static constexpr std::uint32_t k_mdb_embed_sig_offset = 0x7C;
static constexpr std::uint32_t k_mdb_embed_extent_offset = 0x7E;

// VH finderInfo slots used by Mac OS X for hot-file recording times (Mac epoch).
static constexpr std::uint32_t k_finder_info_hot_file_start = 5;
static constexpr std::uint32_t k_finder_info_hot_file_end = 6;

// Hot Files B-tree (TN1150 / Apple hfs_hotfiles.h).
static constexpr const char* k_hot_files_file_name = ".hotfiles.btree";
static constexpr std::uint32_t k_hot_file_lookup_tag = 0xFFFFFFFFu;
static constexpr std::uint32_t k_hot_file_min_temperature = 24;
static constexpr std::uint32_t k_hot_file_default_duration = 3600u * 60u; // 60 hours
static constexpr std::uint32_t k_hot_file_default_threshold = 24;
static constexpr std::uint32_t k_hot_file_default_max_file_count = 1000;
// HotFileKey after B-tree keyLength: forkType(1)+pad(1)+temperature(4)+fileID(4).
static constexpr std::uint16_t k_hot_file_key_length = 10;
// HotFilesInfo in header user-data record (big-endian fields).
static constexpr std::uint32_t k_hot_files_info_size = 32;

struct hot_files_info
{
    std::uint32_t magic = 0; // 'HOTF' / 0x484F5446 when stamped
    std::uint32_t version = 1;
    std::uint32_t duration = 0;  // sample period (seconds)
    std::uint32_t timebase = 0;  // recording start (Mac epoch)
    std::uint32_t timeleft = 0;  // remaining in period
    std::uint32_t threshold = 0; // admission temperature
    std::uint32_t max_file_count = 0;
    std::uint32_t reserved = 0;
};

static constexpr std::uint32_t k_hot_files_info_magic = 0x484F5446u; // 'HOTF'

static constexpr std::uint32_t k_volume_header_offset = 1024;
static constexpr std::uint32_t k_volume_header_size = 512;
// Bytes from the end of the volume to the start of the alternate header.
static constexpr std::uint32_t k_alternate_volume_header_offset = 1024;
static constexpr std::uint32_t k_default_block_size = 4096;
static constexpr std::uint32_t k_catalog_node_size = 4096;
// macOS often uses 8192-byte catalog nodes on multi-GiB volumes.
static constexpr std::uint32_t k_max_node_size = 8192;
static constexpr std::uint32_t k_max_allocation_block_size = 8192;
static constexpr std::uint32_t k_journal_staging_size = 8192;
static constexpr std::uint32_t k_max_utf16_name = 255;
static constexpr std::uint32_t k_max_utf8_path = 255;

static constexpr std::uint32_t k_cn_root_parent = 1;
static constexpr std::uint32_t k_cn_root_folder = 2;
static constexpr std::uint32_t k_cn_extents_file = 3;
static constexpr std::uint32_t k_cn_catalog_file = 4;
static constexpr std::uint32_t k_cn_bad_block_file = 5;
static constexpr std::uint32_t k_cn_allocation_file = 6;
static constexpr std::uint32_t k_cn_startup_file = 7;
static constexpr std::uint32_t k_cn_attributes_file = 8;
static constexpr std::uint32_t k_cn_repair_catalog = 14;
static constexpr std::uint32_t k_cn_bogus_extent = 15;
static constexpr std::uint32_t k_cn_first_user = 16;

// HFSPlusVolumeHeader.attributes bits (TN1150 / hfs_format.h).
static constexpr std::uint32_t k_attr_unmounted = 1u << 8;
static constexpr std::uint32_t k_attr_spared_blocks = 1u << 9;
static constexpr std::uint32_t k_attr_no_cache_required = 1u << 10;
static constexpr std::uint32_t k_attr_boot_volume_inconsistent = 1u << 11;
static constexpr std::uint32_t k_attr_catalog_node_ids_reused = 1u << 12;
static constexpr std::uint32_t k_attr_journaled = 1u << 13;
static constexpr std::uint32_t k_attr_software_lock = 1u << 15;

static constexpr std::uint8_t k_node_leaf = 0xFF;
static constexpr std::uint8_t k_node_index = 0x00;
static constexpr std::uint8_t k_node_header = 0x01;
static constexpr std::uint8_t k_node_map = 0x02;

// BTHeaderRec.attributes bits (TN1150).
static constexpr std::uint32_t k_bt_bad_close_mask = 0x00000001;
static constexpr std::uint32_t k_bt_big_keys_mask = 0x00000002;
static constexpr std::uint32_t k_bt_variable_index_keys_mask = 0x00000004;

// BTHeaderRec.btreeType values.
static constexpr std::uint8_t k_btree_type_hfs = 0;

static constexpr std::int16_t k_catalog_folder_record = 1;
static constexpr std::int16_t k_catalog_file_record = 2;
static constexpr std::int16_t k_catalog_folder_thread_record = 3;
static constexpr std::int16_t k_catalog_file_thread_record = 4;
// Retained spelling for folder threads; file threads use type 4.
static constexpr std::int16_t k_catalog_thread_record = k_catalog_folder_thread_record;

// HFSPlusCatalogFolder/File.flags bits (Apple hfs_format.h).
static constexpr std::uint16_t k_catalog_file_locked_mask = 0x0001;
static constexpr std::uint16_t k_catalog_thread_exists_mask = 0x0002;
static constexpr std::uint16_t k_catalog_has_attributes_mask = 0x0004;
static constexpr std::uint16_t k_catalog_has_security_mask = 0x0008;
static constexpr std::uint16_t k_catalog_has_folder_count_mask = 0x0010;
static constexpr std::uint16_t k_catalog_has_link_chain_mask = 0x0020;
static constexpr std::uint16_t k_catalog_has_child_link_mask = 0x0040;
static constexpr std::uint16_t k_catalog_has_date_added_mask = 0x0080;

// TN1150 fixed record and key sizes. These are the sizes macOS expects; a
// shorter folder/file record makes the volume unreadable on a Mac.
static constexpr std::uint32_t k_fork_data_size = 80;
static constexpr std::uint32_t k_bsd_info_size = 16;
static constexpr std::uint32_t k_finder_info_size = 16;
static constexpr std::uint16_t k_catalog_folder_record_size = 88;
static constexpr std::uint16_t k_catalog_file_record_size = 248;
static constexpr std::uint16_t k_catalog_thread_min_size = 10;
static constexpr std::uint16_t k_catalog_key_max_length = 516;
static constexpr std::uint16_t k_extent_key_max_length = 10;
// Largest catalog record: a thread with a 255-character name.
static constexpr std::uint32_t k_catalog_record_max = 520;

// Attributes B-tree (TN1150 / hfs_format.h HFSPlusAttr*).
static constexpr std::uint32_t k_attr_rec_inline_data = 0x10;
static constexpr std::uint32_t k_attr_rec_fork_data = 0x20;
static constexpr std::uint32_t k_attr_rec_extents = 0x30;
static constexpr std::uint16_t k_max_attr_name_len = 127;
// Key bytes after the B-tree keyLength field: pad(2)+fileID(4)+startBlock(4)+
// attrNameLen(2)+name(2*N). Empty name => 12; max name => 266.
static constexpr std::uint16_t k_attr_key_min_length = 12;
static constexpr std::uint16_t k_attr_key_max_length =
    static_cast<std::uint16_t>(k_attr_key_min_length + k_max_attr_name_len * 2);
// HFSPlusAttrData header: recordType + reserved[2] + attrSize.
static constexpr std::uint16_t k_attr_inline_header_size = 16;
// Inline attr payload cap: fits in a 4 KiB attributes leaf with a max-length
// key and AttrData header (TN1150 inline records; fork-data still available
// for larger values via encodeForkDataRecord).
static constexpr std::uint16_t k_attr_inline_max_size = 2048;
static constexpr std::uint16_t k_attr_inline_record_max =
    static_cast<std::uint16_t>(k_attr_inline_header_size + k_attr_inline_max_size);
// Large xattrs use AttrForkData (+ AttrExtents when >8 extent descriptors).
static constexpr std::uint32_t k_attr_fork_data_max_size = 65536u;
// HFSPlusAttrForkData: recordType + reserved + ForkData.
static constexpr std::uint16_t k_attr_fork_data_record_size =
    static_cast<std::uint16_t>(4 + 4 + k_fork_data_size);
// HFSPlusAttrExtents: recordType + reserved + 8 extents.
static constexpr std::uint16_t k_attr_extents_record_size = 4 + 4 + 64;

static constexpr std::uint32_t k_hfs_plus_hash_key = 0x000000CF; // case-folding
static constexpr std::uint32_t k_hfs_plus_binary_key = 0x000000BC;

// Catalog record textEncoding hint (Carbon TextEncoding).
// HFS+ names are Unicode; MacRoman (0) is the wrong hint for NFD UTF-16.
static constexpr std::uint32_t k_text_encoding_mac_unicode = 0x7Eu;

// TN1150 hard-link / symlink Finder type+creator (FileInfo in userInfo).
static constexpr std::uint32_t k_hard_link_file_type = 0x686C6E6Bu; // 'hlnk'
static constexpr std::uint32_t k_hfs_plus_creator = 0x6866732Bu;   // 'hfs+'
static constexpr std::uint32_t k_sym_link_file_type = 0x736C6E6Bu;  // 'slnk'
static constexpr std::uint32_t k_sym_link_creator = 0x72686170u;   // 'rhap'
static constexpr std::uint16_t k_finder_has_been_inited = 0x0100;
static constexpr std::uint16_t k_finder_is_invisible = 0x4000;
static constexpr std::uint16_t k_finder_name_locked = 0x1000;
// Private metadata folder: four U+0000 + "HFS+ Private Data" (21 units).
static constexpr std::uint16_t k_private_data_name_len = 21;
static constexpr const char* k_first_link_xattr_name = "com.apple.system.hfs.firstlink";
static constexpr std::uint32_t k_min_link_reference = 100;

// Apple JournalInfoBlock (hfs_format.h): flags, device_signature[8],
// offset at 0x24, size at 0x2C.
static constexpr std::uint32_t k_jib_flags_offset = 0;
static constexpr std::uint32_t k_jib_offset_offset = 0x24;
static constexpr std::uint32_t k_jib_size_offset = 0x2C;
static constexpr std::uint32_t k_ji_journal_in_fs_mask = 0x00000001;
static constexpr std::uint32_t k_ji_journal_need_init_mask = 0x00000004;

// Apple journal_header (vfs_journal.h / TN1150): magic, endian, start, end,
// size, blhdr_size, checksum, jhdr_size. Written in host endian of the
// creator; ms-os writes big-endian.
static constexpr std::uint32_t k_apple_journal_magic = 0x4A4E4C78u; // 'JNLx'
static constexpr std::uint32_t k_apple_journal_endian = 0x12345678u;
static constexpr std::uint32_t k_apple_jnl_start_offset = 8;
static constexpr std::uint32_t k_apple_jnl_end_offset = 16;
static constexpr std::uint32_t k_apple_jnl_size_offset = 24;
static constexpr std::uint32_t k_apple_jnl_blhdr_size_offset = 32;
static constexpr std::uint32_t k_apple_jnl_checksum_offset = 36;
static constexpr std::uint32_t k_apple_jnl_jhdr_size_offset = 40;
// Default sizes for our Apple journal stub (sector-sized header; 1 KiB
// block-list header holds dummy + up to 63 block_info entries).
static constexpr std::uint32_t k_apple_jnl_hdr_size = k_sector_size;
static constexpr std::uint32_t k_apple_blhdr_size = 1024;

struct extent
{
    std::uint32_t start_block = 0;
    std::uint32_t block_count = 0;
};

struct fork_data
{
    std::uint64_t logical_size = 0;
    std::uint32_t clump_size = 0;
    std::uint32_t total_blocks = 0;
    std::array<extent, 8> extents{};
};

// HFSPlusBSDInfo (16 bytes). A zero fileMode tells macOS the volume carries
// no POSIX permissions, so mount-time uid/gid/mode defaults apply.
struct bsd_info
{
    std::uint32_t owner_id = 0;
    std::uint32_t group_id = 0;
    std::uint8_t admin_flags = 0;
    std::uint8_t owner_flags = 0;
    std::uint16_t file_mode = 0;
    std::uint32_t special = 0; // iNodeNum / linkCount / rawDevice union
};

// FndrDirInfo / FndrFileInfo / FndrOpaqueInfo are opaque to ms-os; they are
// carried through verbatim so Finder metadata survives a round trip.
using finder_info = std::array<std::uint8_t, k_finder_info_size>;

struct volume_header
{
    std::uint16_t signature = 0;
    std::uint16_t version = 0;
    std::uint32_t attributes = 0;
    std::uint32_t last_mounted_version = 0;
    std::uint32_t journal_info_block = 0;
    std::uint32_t create_date = 0;
    std::uint32_t modify_date = 0;
    std::uint32_t backup_date = 0;
    std::uint32_t checked_date = 0;
    std::uint32_t file_count = 0;
    std::uint32_t folder_count = 0;
    std::uint32_t block_size = k_default_block_size;
    std::uint32_t total_blocks = 0;
    std::uint32_t free_blocks = 0;
    std::uint32_t next_allocation = 1;
    std::uint32_t rsrc_clump_size = k_default_block_size;
    std::uint32_t data_clump_size = k_default_block_size;
    std::uint32_t next_catalog_id = k_cn_first_user;
    std::uint32_t write_count = 0;
    std::uint64_t encodings_bitmap = 1; // MacRoman bit
    std::array<std::uint32_t, 8> finder_info{};
    fork_data allocation_file{};
    fork_data extents_file{};
    fork_data catalog_file{};
    fork_data attributes_file{};
    fork_data startup_file{};
};

inline void read_extent(const std::uint8_t* p, extent& e)
{
    e.start_block = load_be32(p);
    e.block_count = load_be32(p + 4);
}

inline void write_extent(std::uint8_t* p, const extent& e)
{
    store_be32(p, e.start_block);
    store_be32(p + 4, e.block_count);
}

inline void read_bsd_info(const std::uint8_t* p, bsd_info& b)
{
    b.owner_id = load_be32(p + 0);
    b.group_id = load_be32(p + 4);
    b.admin_flags = p[8];
    b.owner_flags = p[9];
    b.file_mode = load_be16(p + 10);
    b.special = load_be32(p + 12);
}

inline void write_bsd_info(std::uint8_t* p, const bsd_info& b)
{
    store_be32(p + 0, b.owner_id);
    store_be32(p + 4, b.group_id);
    p[8] = b.admin_flags;
    p[9] = b.owner_flags;
    store_be16(p + 10, b.file_mode);
    store_be32(p + 12, b.special);
}

inline bsd_info default_file_bsd_info()
{
    bsd_info b{};
    b.owner_id = 0;
    b.group_id = 0;
    b.file_mode = static_cast<std::uint16_t>(k_s_if_reg | 0644);
    return b;
}

inline bsd_info default_dir_bsd_info()
{
    bsd_info b{};
    b.owner_id = 0;
    b.group_id = 0;
    b.file_mode = static_cast<std::uint16_t>(k_s_if_dir | 0755);
    return b;
}

inline bsd_info default_symlink_bsd_info()
{
    bsd_info b{};
    b.owner_id = 0;
    b.group_id = 0;
    b.file_mode = static_cast<std::uint16_t>(k_s_if_lnk | 0777);
    return b;
}

inline void set_finder_file_type_creator(finder_info& info, std::uint32_t type, std::uint32_t creator)
{
    store_be32(info.data() + 0, type);
    store_be32(info.data() + 4, creator);
}

inline std::uint32_t finder_file_type(const finder_info& info)
{
    return load_be32(info.data() + 0);
}

inline std::uint32_t finder_file_creator(const finder_info& info)
{
    return load_be32(info.data() + 4);
}

inline void set_finder_flags(finder_info& info, std::uint16_t flags)
{
    store_be16(info.data() + 8, flags);
}

inline void fill_private_data_folder_name(std::uint16_t* out, std::uint16_t out_max,
                                      std::uint16_t& out_len)
{
    static constexpr char k_tail[] = "HFS+ Private Data";
    out_len = 0;
    if (out == nullptr || out_max < k_private_data_name_len)
    {
        return;
    }
    out[0] = 0;
    out[1] = 0;
    out[2] = 0;
    out[3] = 0;
    for (std::uint16_t i = 0; k_tail[i] != '\0'; ++i)
    {
        out[static_cast<std::uint16_t>(4 + i)] =
            static_cast<std::uint16_t>(static_cast<unsigned char>(k_tail[i]));
    }
    out_len = k_private_data_name_len;
}

[[nodiscard]] inline bool is_hard_link_file(const finder_info& user_info)
{
    return finder_file_type(user_info) == k_hard_link_file_type &&
           finder_file_creator(user_info) == k_hfs_plus_creator;
}

[[nodiscard]] inline bool is_sym_link_mode(std::uint16_t file_mode)
{
    return (file_mode & k_s_ifmt) == k_s_if_lnk;
}

inline void read_fork_data(const std::uint8_t* p, fork_data& f)
{
    f.logical_size = load_be64(p);
    f.clump_size = load_be32(p + 8);
    f.total_blocks = load_be32(p + 12);
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        read_extent(p + 16 + i * 8, f.extents[i]);
    }
}

inline void write_fork_data(std::uint8_t* p, const fork_data& f)
{
    store_be64(p, f.logical_size);
    store_be32(p + 8, f.clump_size);
    store_be32(p + 12, f.total_blocks);
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        write_extent(p + 16 + i * 8, f.extents[i]);
    }
}

// Decode 512-byte volume header image into host VolumeHeader.
[[nodiscard]] inline bool decode_volume_header(const std::uint8_t* raw, volume_header& vh)
{
    vh.signature = load_be16(raw + 0);
    vh.version = load_be16(raw + 2);
    if (vh.signature != k_sig_hfs_plus && vh.signature != k_sig_hfs_x)
    {
        return false;
    }
    vh.attributes = load_be32(raw + 4);
    vh.last_mounted_version = load_be32(raw + 8);
    vh.journal_info_block = load_be32(raw + 12);
    vh.create_date = load_be32(raw + 16);
    vh.modify_date = load_be32(raw + 20);
    vh.backup_date = load_be32(raw + 24);
    vh.checked_date = load_be32(raw + 28);
    vh.file_count = load_be32(raw + 32);
    vh.folder_count = load_be32(raw + 36);
    vh.block_size = load_be32(raw + 40);
    vh.total_blocks = load_be32(raw + 44);
    vh.free_blocks = load_be32(raw + 48);
    vh.next_allocation = load_be32(raw + 52);
    vh.rsrc_clump_size = load_be32(raw + 56);
    vh.data_clump_size = load_be32(raw + 60);
    vh.next_catalog_id = load_be32(raw + 64);
    vh.write_count = load_be32(raw + 68);
    vh.encodings_bitmap = load_be64(raw + 72);
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        vh.finder_info[i] = load_be32(raw + 80 + i * 4);
    }
    read_fork_data(raw + 112, vh.allocation_file);
    read_fork_data(raw + 192, vh.extents_file);
    read_fork_data(raw + 272, vh.catalog_file);
    read_fork_data(raw + 352, vh.attributes_file);
    read_fork_data(raw + 432, vh.startup_file);
    // P2-7: validate the full contract (power-of-two, >= 512, AND
    // <= kMaxAllocationBlockSize) here in the single foundational
    // decode routine, rather than relying on every caller to
    // separately re-check the upper bound afterward.
    return vh.block_size >= 512 && vh.block_size <= k_max_allocation_block_size &&
           (vh.block_size & (vh.block_size - 1)) == 0;
}

inline void encode_volume_header(std::uint8_t* raw, const volume_header& vh)
{
    std::memset(raw, 0, k_volume_header_size);
    store_be16(raw + 0, vh.signature);
    store_be16(raw + 2, vh.version);
    store_be32(raw + 4, vh.attributes);
    store_be32(raw + 8, vh.last_mounted_version);
    store_be32(raw + 12, vh.journal_info_block);
    store_be32(raw + 16, vh.create_date);
    store_be32(raw + 20, vh.modify_date);
    store_be32(raw + 24, vh.backup_date);
    store_be32(raw + 28, vh.checked_date);
    store_be32(raw + 32, vh.file_count);
    store_be32(raw + 36, vh.folder_count);
    store_be32(raw + 40, vh.block_size);
    store_be32(raw + 44, vh.total_blocks);
    store_be32(raw + 48, vh.free_blocks);
    store_be32(raw + 52, vh.next_allocation);
    store_be32(raw + 56, vh.rsrc_clump_size);
    store_be32(raw + 60, vh.data_clump_size);
    store_be32(raw + 64, vh.next_catalog_id);
    store_be32(raw + 68, vh.write_count);
    store_be64(raw + 72, vh.encodings_bitmap);
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        store_be32(raw + 80 + i * 4, vh.finder_info[i]);
    }
    write_fork_data(raw + 112, vh.allocation_file);
    write_fork_data(raw + 192, vh.extents_file);
    write_fork_data(raw + 272, vh.catalog_file);
    write_fork_data(raw + 352, vh.attributes_file);
    write_fork_data(raw + 432, vh.startup_file);
}

} // namespace hfsplus
} // namespace fs
