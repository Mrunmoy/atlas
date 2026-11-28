// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Dual-mode metadata journal:
//   - Apple JNLx (TN1150): primary for journaled volumes we format
//   - ms-os JNL2: legacy volumes that keep a redo log in startupFile
// Entry payloads live on disk; RAM keeps only the ABN list. Freestanding, no heap.

#include "fs/hfsplus/block_io.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace fs
{
namespace hfsplus
{
static constexpr std::uint32_t k_journal_magic = 0x4A4E4C32u; // 'JNL2'
static constexpr std::uint32_t k_journal_info_dirty = 1u << 0;
// Must stay <= floor((kFormatJournalBlocks*4096 - kAppleJnlHdrSize -
// kAppleBlhdrSize) / 4096) (see hfs_plus_volume.hpp) -- the on-disk Apple
// journal region is the real ceiling; this is just the RAM-side list.
static constexpr std::uint32_t k_max_journal_entries = 39;

// ms-os journal info block: magic, flags, then the journal area geometry.
// The magic distinguishes an ms-os journal from an unrelated startup file
// on a foreign volume, so replay never acts on someone else's bytes.
static constexpr std::uint32_t k_journal_info_magic_offset = 0;
static constexpr std::uint32_t k_journal_info_flags_offset = 4;
static constexpr std::uint32_t k_journal_info_start_offset = 8;
static constexpr std::uint32_t k_journal_info_size_offset = 16;

enum class journal_mode : std::uint8_t
{
    disabled = 0,
    jnl2 = 1,
    apple = 2,
};

class journal
{
public:
    // Legacy ms-os JNL2 bind (info block + data area in allocation blocks).
    void bind(block_io* io, std::uint32_t info_block_abn, std::uint8_t* staging,
              std::uint32_t journal_start_abn, std::uint32_t journal_block_count);

    // Apple journal: JournalInfoBlock at infoBlockAbn; JNLx area at byte
    // offset/size from that block's fields (caller may pass values already
    // read from the JIB).
    void bind_apple(block_io* io, std::uint32_t info_block_abn, std::uint8_t* staging,
                   std::uint64_t journal_byte_offset, std::uint64_t journal_byte_size);

    [[nodiscard]] std::int32_t replay();
    [[nodiscard]] std::int32_t create_empty();
    [[nodiscard]] std::int32_t begin();
    [[nodiscard]] std::int32_t log_block(std::uint32_t abn, const std::uint8_t* data,
                                        std::uint32_t len);
    // Read the latest in-flight logged payload for `abn` (read-your-writes while
    // home blocks stay deferred until commit). found=false when not logged.
    [[nodiscard]] std::int32_t read_logged_block(std::uint32_t abn, std::uint8_t* out, bool& found);
    [[nodiscard]] std::int32_t commit();
    [[nodiscard]] std::int32_t abort();

    void set_inject_fail_after_journal_write(bool v)
    {
        m_inject_fail = v;
    }

    [[nodiscard]] bool dirty() const
    {
        return m_dirty;
    }

    [[nodiscard]] bool in_transaction() const
    {
        return m_in_transaction;
    }

    // False when unbound / foreign unjournaled. Transactions then degrade
    // to no-ops (begin/commit succeed; logBlock fails).
    [[nodiscard]] bool enabled() const
    {
        return m_mode != journal_mode::disabled;
    }

    journal_mode mode() const
    {
        return m_mode;
    }

    // Reports whether a foreign (Apple) journal described by infoBlockAbn has
    // unreplayed transactions. Never modifies the volume.
    [[nodiscard]] static std::int32_t probe_apple_journal(block_io& io, std::uint32_t info_block_abn,
                                                        std::uint8_t* scratch, bool& clean);

    // Apple checksum used for journal_header / block_list_header.
    static std::uint32_t apple_checksum(const std::uint8_t* data, std::uint32_t len);

private:
    [[nodiscard]] std::int32_t read_info_block();
    [[nodiscard]] std::int32_t write_info_block(bool dirty);
    [[nodiscard]] std::int32_t write_journal_area();
    [[nodiscard]] std::int32_t replay_jnl2();
    [[nodiscard]] std::int32_t replay_apple();
    [[nodiscard]] std::int32_t create_empty_apple();
    [[nodiscard]] std::int32_t commit_apple();
    // blhdrSize/jhdrSize describe the journal region's declared
    // geometry, not the transaction currently being written -- pass
    // through whatever was actually read from this volume's header
    // (or, for a genuinely new ms-os-authored transaction /
    // freshly-created journal, ms-os's own kAppleBlhdrSize/
    // kAppleJnlHdrSize) rather than assuming one or the other.
    [[nodiscard]] std::int32_t write_apple_header(std::uint64_t start, std::uint64_t end,
                                                std::uint32_t blhdr_size, std::uint32_t jhdr_size);
    [[nodiscard]] std::int32_t read_apple_header(std::uint64_t& start, std::uint64_t& end,
                                               std::uint32_t& blhdr_size, std::uint32_t& jhdr_size,
                                               bool& little_endian);
    [[nodiscard]] std::int32_t write_apple_transaction();
    [[nodiscard]] std::int32_t apply_apple_transaction(std::uint64_t start, std::uint64_t end,
                                                     std::uint32_t blhdr_size,
                                                     std::uint32_t jhdr_size, bool little_endian);
    [[nodiscard]] std::int32_t read_journal_bytes(std::uint64_t off, std::uint8_t* buf,
                                                std::uint32_t len, std::uint32_t jhdr_size);
    static std::uint64_t journal_txn_length(std::uint64_t start, std::uint64_t end,
                                          std::uint64_t apple_size, std::uint32_t jhdr_size);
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
