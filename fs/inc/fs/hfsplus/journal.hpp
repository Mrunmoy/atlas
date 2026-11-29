// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file journal.hpp
/// @brief HFS+ journal replay and transactions.

// Dual-mode metadata journal:
//   - Apple JNLx (TN1150): primary for journaled volumes we format
//   - ms-os JNL2: legacy volumes that keep a redo log in startup_file
// Entry payloads live on disk; RAM keeps only the ABN list. Freestanding, no heap.

#include "fs/hfsplus/block_io.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief 'JNL2'.
static constexpr std::uint32_t k_journal_magic = 0x4A4E4C32u;
/// @brief Journal info dirty.
static constexpr std::uint32_t k_journal_info_dirty = 1u << 0;
/// @brief Must stay <= floor((k_format_journal_blocks * 4096
/// - k_apple_jnl_hdr_size - k_apple_blhdr_size) /
/// 4096) (see hfs_plus_volume.hpp) -- the on-disk Apple journal region is the real ceiling; this is
/// just the RAM-side list.
static constexpr std::uint32_t k_max_journal_entries = 39;

/// @brief ms-os journal info block: magic, flags, then the journal area geometry. The magic
/// distinguishes an ms-os journal from an unrelated startup file on a foreign volume, so replay
/// never acts on someone else's bytes.
static constexpr std::uint32_t k_journal_info_magic_offset = 0;
/// @brief Journal info flags offset.
static constexpr std::uint32_t k_journal_info_flags_offset = 4;
/// @brief Journal info start offset.
static constexpr std::uint32_t k_journal_info_start_offset = 8;
/// @brief Journal info size offset.
static constexpr std::uint32_t k_journal_info_size_offset = 16;

/// @brief Apple journal or the Elysium journal.
enum class journal_mode : std::uint8_t
{
    disabled = 0,
    jnl2 = 1,
    apple = 2,
};

/// @brief HFS+ journal for metadata transactions.
class journal
{
public:
    // ── lifetime ─────────────────────────────────────────────
    /// @brief Legacy ms-os JNL2 bind (info block + data area in allocation blocks).
    /// @param io Block device.
    /// @param info_block_abn Allocation block of the journal info.
    /// @param staging Staging buffer.
    /// @param journal_start_abn First allocation block of the journal.
    /// @param journal_block_count Number of journal blocks.
    void bind(block_io* io, std::uint32_t info_block_abn, std::uint8_t* staging,
              std::uint32_t journal_start_abn, std::uint32_t journal_block_count);

    /// @brief Apple journal. journal_info_block is at info_block_abn. The JNLx
    /// offset and size come from
    /// that block's fields (caller may pass values already read from the JIB).
    /// @param io Block device.
    /// @param info_block_abn Allocation block of the journal info.
    /// @param staging Staging buffer.
    /// @param journal_byte_offset Byte offset of the journal.
    /// @param journal_byte_size Journal size in bytes.
    void bind_apple(block_io* io, std::uint32_t info_block_abn, std::uint8_t* staging,
                    std::uint64_t journal_byte_offset, std::uint64_t journal_byte_size);

    /// @brief Replay committed journal transactions into the volume.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t replay();
    /// @brief Create an empty journal.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t create_empty();
    // ── transaction ──────────────────────────────────────────
    /// @brief Start a journal transaction.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t begin();
    /// @brief Record one block in the current transaction.
    /// @param abn Allocation block number.
    /// @param data Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t log_block(std::uint32_t abn, const std::uint8_t* data,
                                         std::uint32_t len);
    /// @brief Read the latest in-flight logged payload for `abn` (read-your-writes while home
    /// blocks stay deferred until commit). found=false when not logged.
    /// @param abn Allocation block number.
    /// @param out Result written on success.
    /// @param found True when the record exists.
    /// @return k_fs_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_logged_block(std::uint32_t abn, std::uint8_t* out, bool& found);
    /// @brief Write the journal transaction.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t commit();
    /// @brief Drop the journal transaction.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t abort();

    /// @brief Fail a later test after this many journal writes.
    /// @param v True to fail the next journal write.
    void set_inject_fail_after_journal_write(bool v)
    {
        m_inject_fail = v;
    }

    // ── queries ──────────────────────────────────────────────
    /// @brief Report whether the journal has uncommitted changes.
    /// @return True when it has uncommitted changes.
    [[nodiscard]] bool dirty() const
    {
        return m_dirty;
    }

    /// @brief Report whether a transaction is open.
    /// @return True while a transaction is open.
    [[nodiscard]] bool in_transaction() const
    {
        return m_in_transaction;
    }

    /// @brief False when unbound / foreign unjournaled. Transactions then degrade to no-ops
    /// (begin/commit succeed; log_block fails).
    /// @return True when the journal is enabled.
    [[nodiscard]] bool enabled() const
    {
        return m_mode != journal_mode::disabled;
    }

    /// @brief Return the journal mode.
    /// @return The journal mode.
    journal_mode mode() const
    {
        return m_mode;
    }

    // ── probe ────────────────────────────────────────────────
    /// @brief Reports whether a foreign (Apple) journal described by info_block_abn has unreplayed
    /// transactions. Never modifies the volume.
    /// @param io Block device.
    /// @param info_block_abn Allocation block of the journal info.
    /// @param scratch Scratch buffer.
    /// @param clean True when the volume is clean.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] static std::int32_t probe_apple_journal(block_io& io,
                                                          std::uint32_t info_block_abn,
                                                          std::uint8_t* scratch, bool& clean);

    /// @brief Apple checksum used for journal_header / block_list_header.
    /// @param data Byte buffer.
    /// @param len Number of bytes.
    /// @return The checksum.
    [[nodiscard]] static std::uint32_t apple_checksum(const std::uint8_t* data, std::uint32_t len);

private:
    // ── helpers ──────────────────────────────────────────────
    /// @brief Read the journal info block.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_info_block();
    /// @brief Write the journal info block.
    /// @param dirty True when the node must be written.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_info_block(bool dirty);
    /// @brief Write bytes into the journal area.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_journal_area();
    /// @brief Replay an Elysium journal.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t replay_jnl2();
    /// @brief Replay an Apple jnl2 journal.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t replay_apple();
    /// @brief Create an empty Apple journal.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t create_empty_apple();
    /// @brief Commit an Apple journal transaction.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t commit_apple();
    /// @brief blhdr_size/jhdr_size describe the journal region's declared geometry, not the
    /// transaction currently being written -- pass through whatever was actually read from this
    /// volume's header (or, for a genuinely new ms-os-authored transaction / freshly-created
    /// journal, use k_apple_blhdr_size and k_apple_jnl_hdr_size) rather than one or the
    /// other.
    /// @param start Start offset in the journal.
    /// @param end End offset in the journal.
    /// @param blhdr_size Block list header size in bytes.
    /// @param jhdr_size Journal header size in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_apple_header(std::uint64_t start, std::uint64_t end,
                                                  std::uint32_t blhdr_size,
                                                  std::uint32_t jhdr_size);
    /// @brief Read the Apple journal header.
    /// @param start Start offset in the journal.
    /// @param end End offset in the journal.
    /// @param blhdr_size Block list header size in bytes.
    /// @param jhdr_size Journal header size in bytes.
    /// @param little_endian True for little-endian bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_apple_header(std::uint64_t& start, std::uint64_t& end,
                                                 std::uint32_t& blhdr_size,
                                                 std::uint32_t& jhdr_size, bool& little_endian);
    /// @brief Write one Apple journal transaction.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_apple_transaction();
    /// @brief Apply one Apple transaction to the volume.
    /// @param start Start offset in the journal.
    /// @param end End offset in the journal.
    /// @param blhdr_size Block list header size in bytes.
    /// @param jhdr_size Journal header size in bytes.
    /// @param little_endian True for little-endian bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t apply_apple_transaction(std::uint64_t start, std::uint64_t end,
                                                       std::uint32_t blhdr_size,
                                                       std::uint32_t jhdr_size, bool little_endian);
    /// @brief Read bytes from the journal area.
    /// @param off Offset in bytes.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @param jhdr_size Journal header size in bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_journal_bytes(std::uint64_t off, std::uint8_t* buf,
                                                  std::uint32_t len, std::uint32_t jhdr_size);
    /// @brief Return the length of the open transaction.
    /// @param start Start offset in the journal.
    /// @param end End offset in the journal.
    /// @param apple_size Apple journal size in bytes.
    /// @param jhdr_size Journal header size in bytes.
    /// @return The length of the open transaction.
    static std::uint64_t journal_txn_length(std::uint64_t start, std::uint64_t end,
                                            std::uint64_t apple_size, std::uint32_t jhdr_size);
    /// @brief Move the journal head past a committed transaction.
    /// @param off Offset in bytes.
    /// @param add True to allocate the blocks.
    /// @param apple_size Apple journal size in bytes.
    /// @param jhdr_size Journal header size in bytes.
    /// @return The new journal head offset.
    static std::uint64_t journal_advance(std::uint64_t off, std::uint64_t add,
                                         std::uint64_t apple_size, std::uint32_t jhdr_size);

    block_io* m_io = nullptr;
    journal_mode m_mode = journal_mode::disabled;
    std::uint32_t m_info_block_abn = 0;
    std::uint32_t m_journal_start_abn = 0;
    std::uint32_t m_journal_block_count = 0;
    std::uint64_t m_apple_offset = 0;
    std::uint64_t m_apple_size = 0;
    std::uint8_t* m_staging = nullptr;
    bool m_dirty = false;
    bool m_in_transaction = false;
    bool m_inject_fail = false;
    std::uint32_t m_sequence = 0;
    std::uint32_t m_entry_count = 0;
    std::array<std::uint32_t, k_max_journal_entries> m_entry_abns{};
};

} // namespace hfsplus
} // namespace fs
} // namespace elysium
