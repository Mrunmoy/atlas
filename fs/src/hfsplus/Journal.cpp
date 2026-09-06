#include "fs/hfsplus/Journal.h"

#include "fs/hfsplus/Endian.h"

#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        void Journal::bind(BlockIo *io, std::uint32_t infoBlockAbn, std::uint8_t *staging,
                           std::uint32_t journalStartAbn, std::uint32_t journalBlockCount)
        {
            m_io = io;
            m_infoBlockAbn = infoBlockAbn;
            m_staging = staging;
            m_journalStartAbn = journalStartAbn;
            m_journalBlockCount = journalBlockCount;
            // ABN 0 holds the volume header, so it can never be a journal info block.
            m_enabled = io != nullptr && staging != nullptr && infoBlockAbn != 0 &&
                        journalStartAbn != 0 && journalBlockCount >= 2;
            m_dirty = false;
            m_inTransaction = false;
            m_entryCount = 0;
            m_sequence = 0;
        }

        std::int32_t Journal::probeAppleJournal(BlockIo &io, std::uint32_t infoBlockAbn,
                                                std::uint8_t *scratch, bool &clean)
        {
            clean = false;
            if (scratch == nullptr || infoBlockAbn == 0)
            {
                return kFsErrInvalid;
            }

            const std::int32_t ri = io.readBlock(infoBlockAbn, scratch, io.blockSize());
            if (ri != kFsOk)
            {
                return ri;
            }

            const std::uint32_t flags = loadBe32(scratch + kJibFlagsOffset);
            if ((flags & kJiJournalInFsMask) == 0)
            {
                // External journal device; ms-os cannot see it.
                return kFsOk;
            }

            if ((flags & kJiJournalNeedInitMask) != 0)
            {
                // Apple asked for re-init, so the journal contents are meaningless.
                clean = true;
                return kFsOk;
            }

            const std::uint64_t offset = loadBe64(scratch + kJibOffsetOffset);
            const std::uint64_t size = loadBe64(scratch + kJibSizeOffset);
            if (size < kSectorSize)
            {
                return kFsErrCorrupt;
            }

            const std::int32_t rh = io.readBytes(offset, scratch, kSectorSize);
            if (rh != kFsOk)
            {
                return rh;
            }

            // journal_header is written in the byte order of the machine that created
            // it, so accept either. start == end means there is nothing to replay.
            const std::uint32_t beMagic = loadBe32(scratch);
            const std::uint32_t leMagic = loadLe32(scratch);
            if (beMagic == kAppleJournalMagic)
            {
                clean = loadBe64(scratch + kAppleJnlStartOffset) ==
                        loadBe64(scratch + kAppleJnlEndOffset);
                return kFsOk;
            }

            if (leMagic == kAppleJournalMagic)
            {
                clean = loadLe64(scratch + kAppleJnlStartOffset) ==
                        loadLe64(scratch + kAppleJnlEndOffset);
                return kFsOk;
            }

            return kFsErrCorrupt;
        }

        std::int32_t Journal::readInfoBlock()
        {
            if (m_io == nullptr)
            {
                return kFsErrInvalid;
            }

            std::array<std::uint8_t, kMaxAllocationBlockSize> block{};
            const std::int32_t rc =
                m_io->readBlock(m_infoBlockAbn, block.data(), m_io->blockSize());
            if (rc != kFsOk)
            {
                return rc;
            }

            if (loadBe32(block.data() + kJournalInfoMagicOffset) != kJournalMagic)
            {
                // Not an ms-os journal info block. Disable rather than interpret
                // arbitrary bytes as a dirty flag and replay over live metadata.
                m_enabled = false;
                m_dirty = false;
                return kFsOk;
            }

            const std::uint32_t flags = loadBe32(block.data() + kJournalInfoFlagsOffset);
            m_dirty = (flags & kJournalInfoDirty) != 0;
            return kFsOk;
        }

        std::int32_t Journal::writeInfoBlock(bool dirty)
        {
            if (m_io == nullptr)
            {
                return kFsErrInvalid;
            }

            std::array<std::uint8_t, kMaxAllocationBlockSize> block{};
            std::memset(block.data(), 0, block.size());
            storeBe32(block.data() + kJournalInfoMagicOffset, kJournalMagic);
            storeBe32(block.data() + kJournalInfoFlagsOffset, dirty ? kJournalInfoDirty : 0);
            storeBe64(block.data() + kJournalInfoStartOffset,
                      static_cast<std::uint64_t>(m_journalStartAbn) * m_io->blockSize());
            storeBe64(block.data() + kJournalInfoSizeOffset,
                      static_cast<std::uint64_t>(m_journalBlockCount) * m_io->blockSize());
            m_dirty = dirty;
            return m_io->writeBlock(m_infoBlockAbn, block.data(), m_io->blockSize());
        }

        std::int32_t Journal::createEmpty()
        {
            m_dirty = false;
            m_inTransaction = false;
            m_entryCount = 0;
            m_sequence = 0;
            if (!m_enabled)
            {
                return kFsOk;
            }
            return writeInfoBlock(false);
        }

        std::int32_t Journal::replay()
        {
            if (!m_enabled)
            {
                return kFsOk;
            }

            const std::int32_t ri = readInfoBlock();
            if (ri != kFsOk)
            {
                return ri;
            }

            if (!m_enabled || !m_dirty)
            {
                return kFsOk;
            }

            if (m_journalBlockCount < 2 || m_staging == nullptr)
            {
                return kFsErrCorrupt;
            }

            const std::int32_t hr =
                m_io->readBlock(m_journalStartAbn, m_staging, m_io->blockSize());
            if (hr != kFsOk)
            {
                return hr;
            }

            const std::uint32_t magic = loadBe32(m_staging);
            const std::uint32_t count = loadBe32(m_staging + 8);
            const std::uint32_t maxDataBlocks = m_journalBlockCount - 1;
            // Dirty bit is set before the journal header is written. A power loss (or a
            // stale dirty flag on recycled media) can leave dirty=1 with no valid JNL2
            // header. Drop the incomplete transaction rather than failing mount.
            if (magic != kJournalMagic || count > maxDataBlocks || count > kMaxJournalEntries)
            {
                return writeInfoBlock(false);
            }

            std::array<std::uint8_t, kMaxAllocationBlockSize> data{};
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const std::uint32_t abn = loadBe32(m_staging + 16 + i * 4);
                const std::int32_t rr =
                    m_io->readBlock(m_journalStartAbn + 1 + i, data.data(), m_io->blockSize());
                if (rr != kFsOk)
                {
                    return rr;
                }

                const std::int32_t wr = m_io->writeBlock(abn, data.data(), m_io->blockSize());
                if (wr != kFsOk)
                {
                    return wr;
                }
            }

            return writeInfoBlock(false);
        }

        std::int32_t Journal::begin()
        {
            m_inTransaction = true;
            m_entryCount = 0;
            return kFsOk;
        }

        std::int32_t Journal::abort()
        {
            m_inTransaction = false;
            m_entryCount = 0;
            return kFsOk;
        }

        std::int32_t Journal::logBlock(std::uint32_t abn, const std::uint8_t *data,
                                       std::uint32_t len)
        {
            if (!m_inTransaction || data == nullptr || !m_enabled)
            {
                return kFsErrInvalid;
            }

            if (len == 0 || len > m_io->blockSize())
            {
                return kFsErrInvalid;
            }

            if (m_entryCount >= kMaxJournalEntries || m_entryCount + 1 >= m_journalBlockCount)
            {
                return kFsErrNoSpace;
            }

            // Stage payload into the journal data area immediately (not in RAM).
            std::memset(m_staging, 0, m_io->blockSize());
            std::memcpy(m_staging, data, len);
            const std::int32_t wr = m_io->writeBlock(m_journalStartAbn + 1 + m_entryCount,
                                                     m_staging, m_io->blockSize());
            if (wr != kFsOk)
            {
                return wr;
            }

            m_entryAbns[m_entryCount++] = abn;
            return kFsOk;
        }

        std::int32_t Journal::writeJournalArea()
        {
            if (m_staging == nullptr || m_io == nullptr)
            {
                return kFsErrInvalid;
            }

            std::memset(m_staging, 0, m_io->blockSize());
            storeBe32(m_staging, kJournalMagic);
            storeBe32(m_staging + 4, m_sequence++);
            storeBe32(m_staging + 8, m_entryCount);

            for (std::uint32_t i = 0; i < m_entryCount; ++i)
            {
                storeBe32(m_staging + 16 + i * 4, m_entryAbns[i]);
            }

            return m_io->writeBlock(m_journalStartAbn, m_staging, m_io->blockSize());
        }

        std::int32_t Journal::commit()
        {
            if (!m_inTransaction)
            {
                return kFsErrInvalid;
            }

            if (!m_enabled || m_entryCount == 0)
            {
                m_inTransaction = false;
                m_entryCount = 0;
                return kFsOk;
            }

            // Persist journal header/payload index first, then the dirty marker.
            // Marking dirty before the header can leave a dirty volume with no
            // replayable transaction after power loss.
            const std::int32_t wj = writeJournalArea();
            if (wj != kFsOk)
            {
                return wj;
            }

            const std::int32_t wi = writeInfoBlock(true);
            if (wi != kFsOk)
            {
                return wi;
            }

            if (m_injectFail)
            {
                m_inTransaction = false;
                return kFsErrIo;
            }

            std::array<std::uint8_t, kMaxAllocationBlockSize> data{};
            for (std::uint32_t i = 0; i < m_entryCount; ++i)
            {
                const std::int32_t rr =
                    m_io->readBlock(m_journalStartAbn + 1 + i, data.data(), m_io->blockSize());
                if (rr != kFsOk)
                {
                    return rr;
                }

                const std::int32_t wr =
                    m_io->writeBlock(m_entryAbns[i], data.data(), m_io->blockSize());
                if (wr != kFsOk)
                {
                    return wr;
                }
            }

            m_inTransaction = false;
            m_entryCount = 0;
            return writeInfoBlock(false);
        }

    }  // namespace hfsplus
}  // namespace fs
