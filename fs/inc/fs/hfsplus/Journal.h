#pragma once

// Simple metadata journal for crash consistency (ms-os JNL2 format).
// Entry payloads live in the on-disk journal area; RAM keeps only ABN list.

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
        static constexpr std::uint32_t kMaxJournalEntries = 31;

        class Journal
        {
        public:
            void bind(BlockIo *io, std::uint32_t infoBlockAbn, std::uint8_t *staging,
                      std::uint32_t journalStartAbn, std::uint32_t journalBlockCount);

            std::int32_t replay();
            std::int32_t createEmpty();
            std::int32_t begin();
            std::int32_t logBlock(std::uint32_t abn, const std::uint8_t *data, std::uint32_t len);
            std::int32_t commit();
            std::int32_t abort();

            void setInjectFailAfterJournalWrite(bool v)
            {
                m_injectFail = v;
            }

            bool dirty() const
            {
                return m_dirty;
            }

            bool inTransaction() const
            {
                return m_inTransaction;
            }

        private:
            std::int32_t readInfoBlock();
            std::int32_t writeInfoBlock(bool dirty);
            std::int32_t writeJournalArea();

            BlockIo *m_io = nullptr;
            std::uint32_t m_infoBlockAbn = 0;
            std::uint32_t m_journalStartAbn = 0;
            std::uint32_t m_journalBlockCount = 0;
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
