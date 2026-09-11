#pragma once

// Dual-mode metadata journal:
//   - Apple JNLx (TN1150): primary for journaled volumes we format
//   - ms-os JNL2: legacy volumes that keep a redo log in startupFile
// Entry payloads live on disk; RAM keeps only the ABN list. Freestanding, no heap.

#include "fs/Types.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/OnDisk.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        static constexpr std::uint32_t kJournalMagic = 0x4A4E4C32u;  // 'JNL2'
        static constexpr std::uint32_t kJournalInfoDirty = 1u << 0;
        // Must stay <= floor((kFormatJournalBlocks*4096 - kAppleJnlHdrSize -
        // kAppleBlhdrSize) / 4096) (see HfsPlusVolume.h) -- the on-disk Apple
        // journal region is the real ceiling; this is just the RAM-side list.
        static constexpr std::uint32_t kMaxJournalEntries = 39;

        // ms-os journal info block: magic, flags, then the journal area geometry.
        // The magic distinguishes an ms-os journal from an unrelated startup file
        // on a foreign volume, so replay never acts on someone else's bytes.
        static constexpr std::uint32_t kJournalInfoMagicOffset = 0;
        static constexpr std::uint32_t kJournalInfoFlagsOffset = 4;
        static constexpr std::uint32_t kJournalInfoStartOffset = 8;
        static constexpr std::uint32_t kJournalInfoSizeOffset = 16;

        enum class JournalMode : std::uint8_t
        {
            Disabled = 0,
            Jnl2 = 1,
            Apple = 2,
        };

        class Journal
        {
        public:
            // Legacy ms-os JNL2 bind (info block + data area in allocation blocks).
            void bind(BlockIo *io, std::uint32_t infoBlockAbn, std::uint8_t *staging,
                      std::uint32_t journalStartAbn, std::uint32_t journalBlockCount);

            // Apple journal: JournalInfoBlock at infoBlockAbn; JNLx area at byte
            // offset/size from that block's fields (caller may pass values already
            // read from the JIB).
            void bindApple(BlockIo *io, std::uint32_t infoBlockAbn, std::uint8_t *staging,
                           std::uint64_t journalByteOffset, std::uint64_t journalByteSize);

            [[nodiscard]] std::int32_t replay();
            [[nodiscard]] std::int32_t createEmpty();
            [[nodiscard]] std::int32_t begin();
            [[nodiscard]] std::int32_t logBlock(std::uint32_t abn, const std::uint8_t *data,
                                                std::uint32_t len);
            // Read the latest in-flight logged payload for `abn` (read-your-writes while
            // home blocks stay deferred until commit). found=false when not logged.
            [[nodiscard]] std::int32_t readLoggedBlock(std::uint32_t abn, std::uint8_t *out,
                                                       bool &found);
            [[nodiscard]] std::int32_t commit();
            [[nodiscard]] std::int32_t abort();

            void setInjectFailAfterJournalWrite(bool v)
            {
                m_injectFail = v;
            }

            [[nodiscard]] bool dirty() const
            {
                return m_dirty;
            }

            [[nodiscard]] bool inTransaction() const
            {
                return m_inTransaction;
            }

            // False when unbound / foreign unjournaled. Transactions then degrade
            // to no-ops (begin/commit succeed; logBlock fails).
            [[nodiscard]] bool enabled() const
            {
                return m_mode != JournalMode::Disabled;
            }

            JournalMode mode() const
            {
                return m_mode;
            }

            // Reports whether a foreign (Apple) journal described by infoBlockAbn has
            // unreplayed transactions. Never modifies the volume.
            [[nodiscard]] static std::int32_t probeAppleJournal(BlockIo &io,
                                                                std::uint32_t infoBlockAbn,
                                                                std::uint8_t *scratch, bool &clean);

            // Apple checksum used for journal_header / block_list_header.
            static std::uint32_t appleChecksum(const std::uint8_t *data, std::uint32_t len);

        private:
            [[nodiscard]] std::int32_t readInfoBlock();
            [[nodiscard]] std::int32_t writeInfoBlock(bool dirty);
            [[nodiscard]] std::int32_t writeJournalArea();
            [[nodiscard]] std::int32_t replayJnl2();
            [[nodiscard]] std::int32_t replayApple();
            [[nodiscard]] std::int32_t createEmptyApple();
            [[nodiscard]] std::int32_t commitApple();
            // blhdrSize/jhdrSize describe the journal region's declared
            // geometry, not the transaction currently being written -- pass
            // through whatever was actually read from this volume's header
            // (or, for a genuinely new ms-os-authored transaction /
            // freshly-created journal, ms-os's own kAppleBlhdrSize/
            // kAppleJnlHdrSize) rather than assuming one or the other.
            [[nodiscard]] std::int32_t writeAppleHeader(std::uint64_t start, std::uint64_t end,
                                                        std::uint32_t blhdrSize,
                                                        std::uint32_t jhdrSize);
            [[nodiscard]] std::int32_t readAppleHeader(std::uint64_t &start, std::uint64_t &end,
                                                       std::uint32_t &blhdrSize,
                                                       std::uint32_t &jhdrSize, bool &littleEndian);
            [[nodiscard]] std::int32_t writeAppleTransaction();
            [[nodiscard]] std::int32_t applyAppleTransaction(std::uint64_t start, std::uint64_t end,
                                                             std::uint32_t blhdrSize,
                                                             std::uint32_t jhdrSize,
                                                             bool littleEndian);
            [[nodiscard]] std::int32_t readJournalBytes(std::uint64_t off, std::uint8_t *buf,
                                                        std::uint32_t len, std::uint32_t jhdrSize);
            static std::uint64_t journalTxnLength(std::uint64_t start, std::uint64_t end,
                                                  std::uint64_t appleSize, std::uint32_t jhdrSize);
            static std::uint64_t journalAdvance(std::uint64_t off, std::uint64_t add,
                                                std::uint64_t appleSize, std::uint32_t jhdrSize);

            BlockIo *m_io = nullptr;
            JournalMode m_mode = JournalMode::Disabled;
            std::uint32_t m_infoBlockAbn = 0;
            std::uint32_t m_journalStartAbn = 0;
            std::uint32_t m_journalBlockCount = 0;
            std::uint64_t m_appleOffset = 0;
            std::uint64_t m_appleSize = 0;
            std::uint8_t *m_staging = nullptr;
            bool m_dirty = false;
            bool m_inTransaction = false;
            bool m_injectFail = false;
            std::uint32_t m_sequence = 0;
            std::uint32_t m_entryCount = 0;
            std::array<std::uint32_t, kMaxJournalEntries> m_entryAbns{};
        };

    }  // namespace hfsplus
}  // namespace fs
