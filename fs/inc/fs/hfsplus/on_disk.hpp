// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file on_disk.hpp
/// @brief HFS+ on-disk records, decoded explicitly.

// HFS+ on-disk constants and packed layout helpers (TN1150 / hfs_format.h).
// Host-endian structs are filled via Endian load/store -- no packed ABI reliance.

#include "fs/hfsplus/endian.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>
#include <cstring>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief 'H+'.
// ── signatures ───────────────────────────────────────────────
static constexpr std::uint16_t k_sig_hfs_plus = 0x482Bu;
/// @brief 'HX'.
static constexpr std::uint16_t k_sig_hfs_x = 0x4858u;
/// @brief 'BD' classic HFS MDB.
static constexpr std::uint16_t k_sig_hfs_mdb = 0x4244u;
/// @brief Version hfs plus.
static constexpr std::uint16_t k_version_hfs_plus = 4;
/// @brief Version hfs x.
static constexpr std::uint16_t k_version_hfs_x = 5;
/// @brief 'HFSJ'.
static constexpr std::uint32_t k_mount_version_hfs_j = 0x4846534Au;
/// @brief '10.0'.
static constexpr std::uint32_t k_mount_version_hfs_plus = 0x31302E30u;

/// @brief Classic HFS Master Directory Block (wrapper) field offsets.
static constexpr std::uint32_t k_mdb_sig_offset = 0;
/// @brief Mdb al blk siz offset.
static constexpr std::uint32_t k_mdb_al_blk_siz_offset = 0x14;
/// @brief Mdb al bl st offset.
static constexpr std::uint32_t k_mdb_al_bl_st_offset = 0x1C;
/// @brief Mdb embed sig offset.
static constexpr std::uint32_t k_mdb_embed_sig_offset = 0x7C;
/// @brief Mdb embed extent offset.
static constexpr std::uint32_t k_mdb_embed_extent_offset = 0x7E;

/// @brief VH finder_info slots used by Mac OS X for hot-file recording times (Mac epoch).
// ── hot-files ────────────────────────────────────────────────
static constexpr std::uint32_t k_finder_info_hot_file_start = 5;
/// @brief Finder info hot file end.
static constexpr std::uint32_t k_finder_info_hot_file_end = 6;

/// @brief Hot Files B-tree (TN1150 / Apple hfs_hotfiles.h).
static constexpr const char* k_hot_files_file_name = ".hotfiles.btree";
/// @brief Hot file lookup tag.
static constexpr std::uint32_t k_hot_file_lookup_tag = 0xFFFFFFFFu;
/// @brief Hot file min temperature.
static constexpr std::uint32_t k_hot_file_min_temperature = 24;
/// @brief 60 hours.
static constexpr std::uint32_t k_hot_file_default_duration = 3600u * 60u;
/// @brief Hot file default threshold.
static constexpr std::uint32_t k_hot_file_default_threshold = 24;
/// @brief Hot file default max file count.
static constexpr std::uint32_t k_hot_file_default_max_file_count = 1000;
/// @brief HotFileKey after B-tree keyLength: fork_type(1)+pad(1)+temperature(4)+file_id(4).
static constexpr std::uint16_t k_hot_file_key_length = 10;
/// @brief hot_files_info in header user-data record (big-endian fields).
static constexpr std::uint32_t k_hot_files_info_size = 32;

/// @brief Hot files B-tree header info.
struct hot_files_info
{
    /// @brief 'HOTF' / 0x484F5446 when stamped.
    std::uint32_t magic = 0;
    std::uint32_t version = 1;
    /// @brief sample period (seconds).
    std::uint32_t duration = 0;
    /// @brief recording start (Mac epoch).
    std::uint32_t timebase = 0;
    /// @brief remaining in period.
    std::uint32_t timeleft = 0;
    /// @brief admission temperature.
    std::uint32_t threshold = 0;
    std::uint32_t max_file_count = 0;
    std::uint32_t reserved = 0;
};

/// @brief 'HOTF'.
static constexpr std::uint32_t k_hot_files_info_magic = 0x484F5446u;

/// @brief Volume header offset.
// ── layout ───────────────────────────────────────────────────
static constexpr std::uint32_t k_volume_header_offset = 1024;
/// @brief Volume header size.
static constexpr std::uint32_t k_volume_header_size = 512;
/// @brief Bytes from the end of the volume to the start of the alternate header.
static constexpr std::uint32_t k_alternate_volume_header_offset = 1024;
/// @brief Default block size.
static constexpr std::uint32_t k_default_block_size = 4096;
/// @brief Catalog node size.
static constexpr std::uint32_t k_catalog_node_size = 4096;
/// @brief macOS often uses 8192-byte catalog nodes on multi-GiB volumes.
static constexpr std::uint32_t k_max_node_size = 8192;
/// @brief Max allocation block size.
static constexpr std::uint32_t k_max_allocation_block_size = 8192;
/// @brief Journal staging size.
static constexpr std::uint32_t k_journal_staging_size = 8192;
/// @brief Max utf16 name.
static constexpr std::uint32_t k_max_utf16_name = 255;
/// @brief Max utf8 path.
static constexpr std::uint32_t k_max_utf8_path = 255;

/// @brief Cn root parent.
// ── catalog ──────────────────────────────────────────────────
static constexpr std::uint32_t k_cn_root_parent = 1;
/// @brief Cn root folder.
static constexpr std::uint32_t k_cn_root_folder = 2;
/// @brief Cn extents file.
static constexpr std::uint32_t k_cn_extents_file = 3;
/// @brief Cn catalog file.
static constexpr std::uint32_t k_cn_catalog_file = 4;
/// @brief Cn bad block file.
static constexpr std::uint32_t k_cn_bad_block_file = 5;
/// @brief Cn allocation file.
static constexpr std::uint32_t k_cn_allocation_file = 6;
/// @brief Cn startup file.
static constexpr std::uint32_t k_cn_startup_file = 7;
/// @brief Cn attributes file.
static constexpr std::uint32_t k_cn_attributes_file = 8;
/// @brief Cn repair catalog.
static constexpr std::uint32_t k_cn_repair_catalog = 14;
/// @brief Cn bogus extent.
static constexpr std::uint32_t k_cn_bogus_extent = 15;
/// @brief Cn first user.
static constexpr std::uint32_t k_cn_first_user = 16;

/// @brief HFSPlusVolumeHeader.attributes bits (TN1150 / hfs_format.h).
// ── attributes ───────────────────────────────────────────────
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

/// @brief BTHeaderRec.attributes bits (TN1150).
static constexpr std::uint32_t k_bt_bad_close_mask = 0x00000001;
/// @brief Bt big keys mask.
static constexpr std::uint32_t k_bt_big_keys_mask = 0x00000002;
/// @brief Bt variable index keys mask.
static constexpr std::uint32_t k_bt_variable_index_keys_mask = 0x00000004;

/// @brief BTHeaderRec.btree_type values.
static constexpr std::uint8_t k_btree_type_hfs = 0;

/// @brief Catalog folder record.
static constexpr std::int16_t k_catalog_folder_record = 1;
/// @brief Catalog file record.
static constexpr std::int16_t k_catalog_file_record = 2;
/// @brief Catalog folder thread record.
static constexpr std::int16_t k_catalog_folder_thread_record = 3;
/// @brief Catalog file thread record.
static constexpr std::int16_t k_catalog_file_thread_record = 4;
/// @brief Retained spelling for folder threads; file threads use type 4.
static constexpr std::int16_t k_catalog_thread_record = k_catalog_folder_thread_record;

/// @brief HFSPlusCatalogFolder/File.flags bits (Apple hfs_format.h).
static constexpr std::uint16_t k_catalog_file_locked_mask = 0x0001;
/// @brief Catalog thread exists mask.
static constexpr std::uint16_t k_catalog_thread_exists_mask = 0x0002;
/// @brief Catalog has attributes mask.
static constexpr std::uint16_t k_catalog_has_attributes_mask = 0x0004;
/// @brief Catalog has security mask.
static constexpr std::uint16_t k_catalog_has_security_mask = 0x0008;
/// @brief Catalog has folder count mask.
static constexpr std::uint16_t k_catalog_has_folder_count_mask = 0x0010;
/// @brief Catalog has link chain mask.
static constexpr std::uint16_t k_catalog_has_link_chain_mask = 0x0020;
/// @brief Catalog has child link mask.
static constexpr std::uint16_t k_catalog_has_child_link_mask = 0x0040;
/// @brief Catalog has date added mask.
static constexpr std::uint16_t k_catalog_has_date_added_mask = 0x0080;

/// @brief TN1150 fixed record and key sizes. These are the sizes macOS expects; a shorter
/// folder/file record makes the volume unreadable on a Mac.
static constexpr std::uint32_t k_fork_data_size = 80;
/// @brief Bsd info size.
static constexpr std::uint32_t k_bsd_info_size = 16;
/// @brief Finder info size.
static constexpr std::uint32_t k_finder_info_size = 16;
/// @brief Catalog folder record size.
static constexpr std::uint16_t k_catalog_folder_record_size = 88;
/// @brief Catalog file record size.
static constexpr std::uint16_t k_catalog_file_record_size = 248;
/// @brief Catalog thread min size.
static constexpr std::uint16_t k_catalog_thread_min_size = 10;
/// @brief Catalog key max length.
static constexpr std::uint16_t k_catalog_key_max_length = 516;
/// @brief Extent key max length.
static constexpr std::uint16_t k_extent_key_max_length = 10;
/// @brief Largest catalog record: a thread with a 255-character name.
static constexpr std::uint32_t k_catalog_record_max = 520;

/// @brief Attributes B-tree (TN1150 / hfs_format.h HFSPlusAttr*).
static constexpr std::uint32_t k_attr_rec_inline_data = 0x10;
/// @brief Attr rec fork data.
static constexpr std::uint32_t k_attr_rec_fork_data = 0x20;
/// @brief Attr rec extents.
static constexpr std::uint32_t k_attr_rec_extents = 0x30;
/// @brief Max attr name len.
static constexpr std::uint16_t k_max_attr_name_len = 127;
/// @brief Key bytes after the B-tree keyLength field: pad(2)+file_id(4)+start_block(4)+
/// attrNameLen(2)+name(2*N). Empty name => 12; max name => 266.
static constexpr std::uint16_t k_attr_key_min_length = 12;
/// @brief Attr key max length.
static constexpr std::uint16_t k_attr_key_max_length =
    static_cast<std::uint16_t>(k_attr_key_min_length + k_max_attr_name_len * 2);
/// @brief HFSPlusAttrData header: record_type + reserved[2] + attrSize.
static constexpr std::uint16_t k_attr_inline_header_size = 16;
/// @brief Inline attr payload cap: fits in a 4 KiB attributes leaf with a max-length key and
/// AttrData header (TN1150 inline records; fork-data still available for larger values via
/// encode_fork_data_record).
static constexpr std::uint16_t k_attr_inline_max_size = 2048;
/// @brief Attr inline record max.
static constexpr std::uint16_t k_attr_inline_record_max =
    static_cast<std::uint16_t>(k_attr_inline_header_size + k_attr_inline_max_size);
/// @brief Large xattrs use AttrForkData (+ AttrExtents when >8 extent descriptors).
static constexpr std::uint32_t k_attr_fork_data_max_size = 65536u;
/// @brief HFSPlusAttrForkData: record_type + reserved + fork_data.
static constexpr std::uint16_t k_attr_fork_data_record_size =
    static_cast<std::uint16_t>(4 + 4 + k_fork_data_size);
/// @brief HFSPlusAttrExtents: record_type + reserved + 8 extents.
static constexpr std::uint16_t k_attr_extents_record_size = 4 + 4 + 64;

/// @brief case-folding.
static constexpr std::uint32_t k_hfs_plus_hash_key = 0x000000CF;
/// @brief Hfs plus binary key.
static constexpr std::uint32_t k_hfs_plus_binary_key = 0x000000BC;

/// @brief Catalog text_encoding hint. HFS+ names are Unicode. MacRoman
/// (0) is the wrong hint for NFD UTF-16.
static constexpr std::uint32_t k_text_encoding_mac_unicode = 0x7Eu;

/// @brief TN1150 hard-link / symlink Finder type+creator (FileInfo in user_info). 'hlnk'.
static constexpr std::uint32_t k_hard_link_file_type = 0x686C6E6Bu;
/// @brief 'hfs+'.
static constexpr std::uint32_t k_hfs_plus_creator = 0x6866732Bu;
/// @brief 'slnk'.
static constexpr std::uint32_t k_sym_link_file_type = 0x736C6E6Bu;
/// @brief 'rhap'.
static constexpr std::uint32_t k_sym_link_creator = 0x72686170u;
/// @brief Finder has been inited.
static constexpr std::uint16_t k_finder_has_been_inited = 0x0100;
/// @brief Finder is invisible.
static constexpr std::uint16_t k_finder_is_invisible = 0x4000;
/// @brief Finder name locked.
static constexpr std::uint16_t k_finder_name_locked = 0x1000;
/// @brief Private metadata folder: four U+0000 + "HFS+ Private Data" (21 units).
static constexpr std::uint16_t k_private_data_name_len = 21;
/// @brief First link xattr name.
static constexpr const char* k_first_link_xattr_name = "com.apple.system.hfs.firstlink";
/// @brief Min link reference.
static constexpr std::uint32_t k_min_link_reference = 100;

/// @brief Apple journal_info_block (hfs_format.h): flags, device_signature[8], offset at 0x24, size
/// at 0x2C.
static constexpr std::uint32_t k_jib_flags_offset = 0;
/// @brief Jib offset offset.
static constexpr std::uint32_t k_jib_offset_offset = 0x24;
/// @brief Jib size offset.
static constexpr std::uint32_t k_jib_size_offset = 0x2C;
/// @brief Ji journal in fs mask.
static constexpr std::uint32_t k_ji_journal_in_fs_mask = 0x00000001;
/// @brief Ji journal need init mask.
static constexpr std::uint32_t k_ji_journal_need_init_mask = 0x00000004;

/// @brief Apple journal_header (vfs_journal.h / TN1150): magic, endian, start, end, size,
/// blhdr_size, checksum, jhdr_size. Written in host endian of the creator; ms-os writes big-endian.
/// 'JNLx'.
static constexpr std::uint32_t k_apple_journal_magic = 0x4A4E4C78u;
/// @brief Apple journal endian.
static constexpr std::uint32_t k_apple_journal_endian = 0x12345678u;
/// @brief Apple jnl start offset.
static constexpr std::uint32_t k_apple_jnl_start_offset = 8;
/// @brief Apple jnl end offset.
static constexpr std::uint32_t k_apple_jnl_end_offset = 16;
/// @brief Apple jnl size offset.
static constexpr std::uint32_t k_apple_jnl_size_offset = 24;
/// @brief Apple jnl blhdr size offset.
static constexpr std::uint32_t k_apple_jnl_blhdr_size_offset = 32;
/// @brief Apple jnl checksum offset.
static constexpr std::uint32_t k_apple_jnl_checksum_offset = 36;
/// @brief Apple jnl jhdr size offset.
static constexpr std::uint32_t k_apple_jnl_jhdr_size_offset = 40;
/// @brief Default sizes for our Apple journal stub (sector-sized header; 1 KiB block-list header
/// holds dummy + up to 63 block_info entries).
static constexpr std::uint32_t k_apple_jnl_hdr_size = k_sector_size;
/// @brief Apple blhdr size.
static constexpr std::uint32_t k_apple_blhdr_size = 1024;

/// @brief One start block and block count.
struct extent
{
    std::uint32_t start_block = 0;
    std::uint32_t block_count = 0;
};

/// @brief Logical size and the first eight extents.
struct fork_data
{
    std::uint64_t logical_size = 0;
    std::uint32_t clump_size = 0;
    std::uint32_t total_blocks = 0;
    std::array<extent, 8> extents{};
};

/// @brief HFSPlusBSDInfo (16 bytes). A zero file_mode tells macOS the volume carries no POSIX
/// permissions, so mount-time uid/gid/mode defaults apply.
struct bsd_info
{
    std::uint32_t owner_id = 0;
    std::uint32_t group_id = 0;
    std::uint8_t admin_flags = 0;
    std::uint8_t owner_flags = 0;
    std::uint16_t file_mode = 0;
    /// @brief iNodeNum / link_count / rawDevice union.
    std::uint32_t special = 0;
};

/// @brief FndrDirInfo / FndrFileInfo / FndrOpaqueInfo are opaque to ms-os; they are carried through
/// verbatim so Finder metadata survives a round trip.
using finder_info = std::array<std::uint8_t, k_finder_info_size>;

/// @brief HFS+ volume header fields.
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
    /// @brief MacRoman bit.
    std::uint64_t encodings_bitmap = 1;
    std::array<std::uint32_t, 8> finder_info{};
    fork_data allocation_file{};
    fork_data extents_file{};
    fork_data catalog_file{};
    fork_data attributes_file{};
    fork_data startup_file{};
};

/// @brief Decode one extent descriptor.
/// @param p Byte pointer.
/// @param e Extent descriptor.
inline void read_extent(const std::uint8_t* p, extent& e)
{
    e.start_block = load_be32(p);
    e.block_count = load_be32(p + 4);
}

/// @brief Encode one extent descriptor.
/// @param p Byte pointer.
/// @param e Extent descriptor.
inline void write_extent(std::uint8_t* p, const extent& e)
{
    store_be32(p, e.start_block);
    store_be32(p + 4, e.block_count);
}

/// @brief Decode BSD permissions.
/// @param p Byte pointer.
/// @param b BSD info.
inline void read_bsd_info(const std::uint8_t* p, bsd_info& b)
{
    b.owner_id = load_be32(p + 0);
    b.group_id = load_be32(p + 4);
    b.admin_flags = p[8];
    b.owner_flags = p[9];
    b.file_mode = load_be16(p + 10);
    b.special = load_be32(p + 12);
}

/// @brief Encode BSD permissions.
/// @param p Byte pointer.
/// @param b BSD info.
inline void write_bsd_info(std::uint8_t* p, const bsd_info& b)
{
    store_be32(p + 0, b.owner_id);
    store_be32(p + 4, b.group_id);
    p[8] = b.admin_flags;
    p[9] = b.owner_flags;
    store_be16(p + 10, b.file_mode);
    store_be32(p + 12, b.special);
}

/// @brief Return the default permissions for a file.
/// @return The default permissions for a file.
inline bsd_info default_file_bsd_info()
{
    bsd_info b{};
    b.owner_id = 0;
    b.group_id = 0;
    b.file_mode = static_cast<std::uint16_t>(k_s_if_reg | 0644);
    return b;
}

/// @brief Return the default permissions for a directory.
/// @return The default permissions for a directory.
inline bsd_info default_dir_bsd_info()
{
    bsd_info b{};
    b.owner_id = 0;
    b.group_id = 0;
    b.file_mode = static_cast<std::uint16_t>(k_s_if_dir | 0755);
    return b;
}

/// @brief Return the default permissions for a symbolic link.
/// @return The default permissions for a symbolic link.
inline bsd_info default_symlink_bsd_info()
{
    bsd_info b{};
    b.owner_id = 0;
    b.group_id = 0;
    b.file_mode = static_cast<std::uint16_t>(k_s_if_lnk | 0777);
    return b;
}

/// @brief Set the Finder type and creator.
/// @param info Finder info.
/// @param type Finder type code.
/// @param creator Finder creator code.
inline void set_finder_file_type_creator(finder_info& info, std::uint32_t type,
                                         std::uint32_t creator)
{
    store_be32(info.data() + 0, type);
    store_be32(info.data() + 4, creator);
}

/// @brief Return the Finder type code.
/// @param info Finder info.
/// @return The Finder type code.
inline std::uint32_t finder_file_type(const finder_info& info)
{
    return load_be32(info.data() + 0);
}

/// @brief Return the Finder creator code.
/// @param info Finder info.
/// @return The Finder creator code.
inline std::uint32_t finder_file_creator(const finder_info& info)
{
    return load_be32(info.data() + 4);
}

/// @brief Set the Finder flags.
/// @param info Finder info.
/// @param flags Open flags.
inline void set_finder_flags(finder_info& info, std::uint16_t flags)
{
    store_be16(info.data() + 8, flags);
}

/// @brief Write the private-directory name used by hard links.
/// @param out Result written on success.
/// @param out_max Capacity of the output buffer.
/// @param out_len Number of bytes written.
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

/// @brief Report whether hard link file.
/// @param user_info Finder user info.
/// @return True when it is hard link file.
[[nodiscard]] inline bool is_hard_link_file(const finder_info& user_info)
{
    return finder_file_type(user_info) == k_hard_link_file_type &&
           finder_file_creator(user_info) == k_hfs_plus_creator;
}

/// @brief Report whether sym link mode.
/// @param file_mode BSD file mode.
/// @return True when it is sym link mode.
[[nodiscard]] inline bool is_sym_link_mode(std::uint16_t file_mode)
{
    return (file_mode & k_s_ifmt) == k_s_if_lnk;
}

/// @brief Decode a fork-data record from bytes.
/// @param p Byte pointer.
/// @param f Fork data.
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

/// @brief Encode a fork-data record into bytes.
/// @param p Byte pointer.
/// @param f Fork data.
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

/// @brief Decode 512-byte volume header image into host volume_header.
/// @param raw Raw on-disk bytes.
/// @param vh Volume header.
/// @return True on success.
// ── decode ───────────────────────────────────────────────────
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
    // <= k_max_allocation_block_size) here in the single foundational
    // decode routine, rather than relying on every caller to
    // separately re-check the upper bound afterward.
    return vh.block_size >= 512 && vh.block_size <= k_max_allocation_block_size &&
           (vh.block_size & (vh.block_size - 1)) == 0;
}

/// @brief Encode the volume header.
/// @param raw Raw on-disk bytes.
/// @param vh Volume header.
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
} // namespace elysium
