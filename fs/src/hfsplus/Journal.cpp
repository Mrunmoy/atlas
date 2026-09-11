#include "fs/hfsplus/Journal.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/FsCcmScratch.h"

#include <algorithm>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            // block_list_header field offsets (TN1150).
            constexpr std::uint32_t kBlhdrMaxBlocksOffset = 0;
            constexpr std::uint32_t kBlhdrNumBlocksOffset = 2;
            constexpr std::uint32_t kBlhdrBytesUsedOffset = 4;
            constexpr std::uint32_t kBlhdrChecksumOffset = 8;
            constexpr std::uint32_t kBlhdrPadOffset = 12;
            constexpr std::uint32_t kBlhdrBinfoOffset = 16;
            constexpr std::uint32_t kBlockInfoSize = 16;

            std::uint16_t loadNative16(const std::uint8_t *p, bool le)
            {
                if (le)
                {
                    return static_cast<std::uint16_t>(p[0]) |
                           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
                }
                return loadBe16(p);
            }

            std::uint32_t loadNative32(const std::uint8_t *p, bool le)
            {
                return le ? loadLe32(p) : loadBe32(p);
            }

            std::uint64_t loadNative64(const std::uint8_t *p, bool le)
            {
                return le ? loadLe64(p) : loadBe64(p);
            }
        }  // namespace

        std::uint32_t Journal::appleChecksum(const std::uint8_t *data, std::uint32_t len)
        {
            std::uint32_t cksum = 0;
            for (std::uint32_t i = 0; i < len; ++i)
            {
                cksum = (cksum << 8) ^ (cksum + data[i]);
            }
            return cksum;
        }

        void Journal::bind(BlockIo *io, std::uint32_t infoBlockAbn, std::uint8_t *staging,
                           std::uint32_t journalStartAbn, std::uint32_t journalBlockCount)
        {
            m_io = io;
            m_infoBlockAbn = infoBlockAbn;
            m_staging = staging;
            m_journalStartAbn = journalStartAbn;
            m_journalBlockCount = journalBlockCount;
            m_appleOffset = 0;
            m_appleSize = 0;
            // ABN 0 holds the volume header, so it can never be a journal info block.
            m_mode = (io != nullptr && staging != nullptr && infoBlockAbn != 0 &&
                      journalStartAbn != 0 && journalBlockCount >= 2)
                         ? JournalMode::Jnl2
                         : JournalMode::Disabled;
            m_dirty = false;
            m_inTransaction = false;
            m_entryCount = 0;
            m_sequence = 0;
        }

        void Journal::bindApple(BlockIo *io, std::uint32_t infoBlockAbn, std::uint8_t *staging,
                                std::uint64_t journalByteOffset, std::uint64_t journalByteSize)
        {
            m_io = io;
            m_infoBlockAbn = infoBlockAbn;
            m_staging = staging;
            m_journalStartAbn = 0;
            m_journalBlockCount = 0;
            m_appleOffset = journalByteOffset;
            m_appleSize = journalByteSize;
            bool ok = (io != nullptr && staging != nullptr && infoBlockAbn != 0 &&
                       journalByteSize >= (kAppleJnlHdrSize + kAppleBlhdrSize + kSectorSize));
            // When the volume size is known, refuse a JIB that places the journal
            // area outside the volume (or wraps uint64). Otherwise journal I/O
            // can alias the volume header after an offset wrap.
            if (ok && io->totalBlocks() != 0 && io->blockSize() != 0)
            {
                const std::uint64_t volBytes =
                    static_cast<std::uint64_t>(io->totalBlocks()) * io->blockSize();
                if (journalByteOffset > volBytes || journalByteSize > volBytes - journalByteOffset)
                {
                    ok = false;
                }
            }
            m_mode = ok ? JournalMode::Apple : JournalMode::Disabled;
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
            if (io.totalBlocks() != 0 && io.blockSize() != 0)
            {
                const std::uint64_t volBytes =
                    static_cast<std::uint64_t>(io.totalBlocks()) * io.blockSize();
                if (offset > volBytes || size > volBytes - offset)
                {
                    return kFsErrCorrupt;
                }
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
            if (m_io == nullptr || m_mode != JournalMode::Jnl2)
            {
                return kFsErrInvalid;
            }

            auto &block = fsIoScratch();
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
                m_mode = JournalMode::Disabled;
                m_dirty = false;
                return kFsOk;
            }

            const std::uint32_t flags = loadBe32(block.data() + kJournalInfoFlagsOffset);
            m_dirty = (flags & kJournalInfoDirty) != 0;
            return kFsOk;
        }

        std::int32_t Journal::writeInfoBlock(bool dirty)
        {
            if (m_io == nullptr || m_mode != JournalMode::Jnl2)
            {
                return kFsErrInvalid;
            }

            auto &block = fsIoScratch();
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

        std::int32_t Journal::writeAppleHeader(std::uint64_t start, std::uint64_t end,
                                               std::uint32_t blhdrSize, std::uint32_t jhdrSize)
        {
            if (m_io == nullptr || m_staging == nullptr || m_mode != JournalMode::Apple)
            {
                return kFsErrInvalid;
            }

            std::memset(m_staging, 0, kAppleJnlHdrSize);
            storeBe32(m_staging, kAppleJournalMagic);
            storeBe32(m_staging + 4, kAppleJournalEndian);
            storeBe64(m_staging + kAppleJnlStartOffset, start);
            storeBe64(m_staging + kAppleJnlEndOffset, end);
            storeBe64(m_staging + kAppleJnlSizeOffset, m_appleSize);
            storeBe32(m_staging + kAppleJnlBlhdrSizeOffset, blhdrSize);
            storeBe32(m_staging + kAppleJnlChecksumOffset, 0);
            storeBe32(m_staging + kAppleJnlJhdrSizeOffset, jhdrSize);
            const std::uint32_t ck = appleChecksum(m_staging, kAppleJnlJhdrSizeOffset + 4);
            storeBe32(m_staging + kAppleJnlChecksumOffset, ck);

            m_dirty = (start != end);
            return m_io->writeBytes(m_appleOffset, m_staging, kAppleJnlHdrSize);
        }

        std::int32_t Journal::readAppleHeader(std::uint64_t &start, std::uint64_t &end,
                                              std::uint32_t &blhdrSize, std::uint32_t &jhdrSize,
                                              bool &littleEndian)
        {
            start = 0;
            end = 0;
            blhdrSize = 0;
            jhdrSize = 0;
            littleEndian = false;
            if (m_io == nullptr || m_staging == nullptr)
            {
                return kFsErrInvalid;
            }

            const std::int32_t rh = m_io->readBytes(m_appleOffset, m_staging, kAppleJnlHdrSize);
            if (rh != kFsOk)
            {
                return rh;
            }

            const std::uint32_t beMagic = loadBe32(m_staging);
            const std::uint32_t leMagic = loadLe32(m_staging);
            if (beMagic == kAppleJournalMagic)
            {
                littleEndian = false;
            }
            else if (leMagic == kAppleJournalMagic)
            {
                littleEndian = true;
            }
            else
            {
                return kFsErrCorrupt;
            }

            start = loadNative64(m_staging + kAppleJnlStartOffset, littleEndian);
            end = loadNative64(m_staging + kAppleJnlEndOffset, littleEndian);
            blhdrSize = loadNative32(m_staging + kAppleJnlBlhdrSizeOffset, littleEndian);
            jhdrSize = loadNative32(m_staging + kAppleJnlJhdrSizeOffset, littleEndian);
            if (jhdrSize < kSectorSize || blhdrSize < kBlhdrBinfoOffset + kBlockInfoSize ||
                blhdrSize > m_appleSize)
            {
                return kFsErrCorrupt;
            }

            // Verify jhdr checksum (TN1150 / Apple journal_header.checksum).
            {
                std::uint8_t hdrCopy[kAppleJnlHdrSize]{};
                std::memcpy(hdrCopy, m_staging, kAppleJnlHdrSize);
                const std::uint32_t stored =
                    loadNative32(hdrCopy + kAppleJnlChecksumOffset, littleEndian);
                std::memset(hdrCopy + kAppleJnlChecksumOffset, 0, 4);
                const std::uint32_t calc = appleChecksum(hdrCopy, kAppleJnlJhdrSizeOffset + 4);
                // A stored checksum of exactly 0 is not "not present" -- real
                // macOS always computes and stores a real checksum, so a zero
                // value here is corruption (or a crafted header trying to
                // bypass validation), not a legitimate legacy convention.
                if (stored != calc)
                {
                    return kFsErrCorrupt;
                }
            }
            return kFsOk;
        }

        std::int32_t Journal::createEmptyApple()
        {
            // JournalInfoBlock: in-FS journal at m_appleOffset / m_appleSize.
            auto &jib = fsIoScratch();
            std::memset(jib.data(), 0, jib.size());
            storeBe32(jib.data() + kJibFlagsOffset, kJiJournalInFsMask);
            storeBe64(jib.data() + kJibOffsetOffset, m_appleOffset);
            storeBe64(jib.data() + kJibSizeOffset, m_appleSize);
            const std::int32_t wj = m_io->writeBlock(m_infoBlockAbn, jib.data(), m_io->blockSize());
            if (wj != kFsOk)
            {
                return wj;
            }

            // Clean JNLx: start == end == jhdr_size (empty circular buffer).
            // A freshly-created journal has no prior geometry to preserve.
            return writeAppleHeader(kAppleJnlHdrSize, kAppleJnlHdrSize, kAppleBlhdrSize,
                                    kAppleJnlHdrSize);
        }

        std::int32_t Journal::createEmpty()
        {
            m_dirty = false;
            m_inTransaction = false;
            m_entryCount = 0;
            m_sequence = 0;
            if (m_mode == JournalMode::Disabled)
            {
                return kFsOk;
            }
            if (m_mode == JournalMode::Apple)
            {
                return createEmptyApple();
            }
            return writeInfoBlock(false);
        }

        std::int32_t Journal::replayJnl2()
        {
            const std::int32_t ri = readInfoBlock();
            if (ri != kFsOk)
            {
                return ri;
            }

            if (m_mode != JournalMode::Jnl2 || !m_dirty)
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

            auto &data = fsIoScratch();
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

        std::uint64_t Journal::journalTxnLength(std::uint64_t start, std::uint64_t end,
                                                std::uint64_t appleSize, std::uint32_t jhdrSize)
        {
            if (start < jhdrSize || end < jhdrSize || start >= appleSize || end > appleSize)
            {
                return 0;
            }
            if (end >= start)
            {
                return end - start;
            }
            return (appleSize - start) + (end - jhdrSize);
        }

        std::uint64_t Journal::journalAdvance(std::uint64_t off, std::uint64_t add,
                                              std::uint64_t appleSize, std::uint32_t jhdrSize)
        {
            if (off < jhdrSize || off >= appleSize || appleSize <= jhdrSize)
            {
                return off;
            }
            const std::uint64_t payload = appleSize - jhdrSize;
            const std::uint64_t rel = (off - jhdrSize + add) % payload;
            return jhdrSize + rel;
        }

        std::int32_t Journal::readJournalBytes(std::uint64_t off, std::uint8_t *buf,
                                               std::uint32_t len, std::uint32_t jhdrSize)
        {
            if (m_io == nullptr || buf == nullptr || len == 0 || off < jhdrSize ||
                off >= m_appleSize)
            {
                return kFsErrInvalid;
            }

            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint32_t chunk = static_cast<std::uint32_t>(
                    std::min(static_cast<std::uint64_t>(len - done), m_appleSize - off));
                const std::int32_t rd = m_io->readBytes(m_appleOffset + off, buf + done, chunk);
                if (rd != kFsOk)
                {
                    return rd;
                }
                done += chunk;
                off = jhdrSize;  // wrap past journal_header
            }
            return kFsOk;
        }

        std::int32_t Journal::applyAppleTransaction(std::uint64_t start, std::uint64_t end,
                                                    std::uint32_t blhdrSize, std::uint32_t jhdrSize,
                                                    bool littleEndian)
        {
            const std::uint64_t txnLen = journalTxnLength(start, end, m_appleSize, jhdrSize);
            if (txnLen == 0 || blhdrSize > kJournalStagingSize || blhdrSize > txnLen)
            {
                return kFsErrCorrupt;
            }

            std::uint64_t listOff = start;
            std::uint64_t consumed = 0;
            // Walk the block_list_header chain (binfo[0].next); single-list has next==0.
            for (std::uint32_t listGuard = 0; listGuard < 16; ++listGuard)
            {
                const std::int32_t rb = readJournalBytes(listOff, m_staging, blhdrSize, jhdrSize);
                if (rb != kFsOk)
                {
                    return rb;
                }

                const std::uint16_t numBlocks =
                    loadNative16(m_staging + kBlhdrNumBlocksOffset, littleEndian);
                const std::uint32_t bytesUsed =
                    loadNative32(m_staging + kBlhdrBytesUsedOffset, littleEndian);
                {
                    const std::uint32_t storedCk =
                        loadNative32(m_staging + kBlhdrChecksumOffset, littleEndian);
                    std::uint8_t blCopy[kJournalStagingSize]{};
                    if (blhdrSize <= sizeof(blCopy))
                    {
                        std::memcpy(blCopy, m_staging, blhdrSize);
                        std::memset(blCopy + kBlhdrChecksumOffset, 0, 4);
                        const std::uint32_t calc = appleChecksum(blCopy, blhdrSize);
                        // See readAppleHeader(): a stored checksum of exactly 0
                        // is corruption, not "not present" -- accepting it here
                        // let a corrupted block_list_header with bogus
                        // numBlocks/binfo/sector/bsize fields through unverified.
                        if (storedCk != calc)
                        {
                            return kFsErrCorrupt;
                        }
                    }
                }
                if (numBlocks < 2 || numBlocks > kMaxJournalEntries + 1)
                {
                    return kFsErrCorrupt;
                }
                if (bytesUsed < blhdrSize || consumed + bytesUsed > txnLen)
                {
                    return kFsErrCorrupt;
                }

                const std::uint32_t binfoBytes = blhdrSize - kBlhdrBinfoOffset;
                if (static_cast<std::uint32_t>(numBlocks) * kBlockInfoSize > binfoBytes)
                {
                    return kFsErrCorrupt;
                }

                // binfo[0].next chains to the next blhdr offset within the journal area
                // (0 = end of chain). Data payload starts immediately after this blhdr.
                const std::uint8_t *b0 = m_staging + kBlhdrBinfoOffset;
                const std::uint32_t nextOff = loadNative32(b0 + 8, littleEndian);

                std::uint64_t dataOff = journalAdvance(listOff, blhdrSize, m_appleSize, jhdrSize);
                auto &data = fsIoScratch();
                for (std::uint16_t i = 1; i < numBlocks; ++i)
                {
                    const std::uint8_t *bi = m_staging + kBlhdrBinfoOffset + i * kBlockInfoSize;
                    const std::uint64_t sector = loadNative64(bi, littleEndian);
                    const std::uint32_t bsize = loadNative32(bi + 8, littleEndian);
                    if (bsize == 0 || bsize > m_io->blockSize() || (bsize % kSectorSize) != 0)
                    {
                        return kFsErrCorrupt;
                    }
                    // sector * 512 must not wrap: a hostile binfo can otherwise
                    // write the replay payload onto the volume header.
                    if (sector > (UINT64_MAX / kSectorSize))
                    {
                        return kFsErrCorrupt;
                    }
                    const std::uint64_t diskOff = sector * kSectorSize;
                    if (m_io->totalBlocks() != 0)
                    {
                        const std::uint64_t volumeBytes =
                            static_cast<std::uint64_t>(m_io->totalBlocks()) * m_io->blockSize();
                        if (diskOff > volumeBytes || bsize > volumeBytes - diskOff)
                        {
                            return kFsErrCorrupt;
                        }
                    }

                    const std::int32_t rd = readJournalBytes(dataOff, data.data(), bsize, jhdrSize);
                    if (rd != kFsOk)
                    {
                        return rd;
                    }

                    const std::int32_t wr = m_io->writeBytes(diskOff, data.data(), bsize);
                    if (wr != kFsOk)
                    {
                        return wr;
                    }
                    dataOff = journalAdvance(dataOff, bsize, m_appleSize, jhdrSize);
                }

                consumed += bytesUsed;
                if (nextOff == 0)
                {
                    break;
                }
                if (nextOff < jhdrSize || nextOff >= m_appleSize)
                {
                    return kFsErrCorrupt;
                }
                listOff = nextOff;
            }

            if (consumed != txnLen)
            {
                return kFsErrCorrupt;
            }
            return kFsOk;
        }

        std::int32_t Journal::replayApple()
        {
            std::uint64_t start = 0;
            std::uint64_t end = 0;
            std::uint32_t blhdrSize = 0;
            std::uint32_t jhdrSize = 0;
            bool littleEndian = false;
            const std::int32_t rh = readAppleHeader(start, end, blhdrSize, jhdrSize, littleEndian);
            if (rh != kFsOk)
            {
                return rh;
            }

            m_dirty = (start != end);
            if (!m_dirty)
            {
                return kFsOk;
            }

            if (start < jhdrSize || end < jhdrSize)
            {
                return kFsErrCorrupt;
            }

            const std::int32_t ar =
                applyAppleTransaction(start, end, blhdrSize, jhdrSize, littleEndian);
            if (ar != kFsOk)
            {
                return ar;
            }

            // Marking clean after replaying an already-pending transaction
            // changes nothing about the journal's declared geometry -- preserve
            // whatever blhdrSize/jhdrSize this volume actually had (which may
            // be a foreign/macOS-authored volume's own values) instead of
            // silently overwriting them with ms-os's own constants.
            return writeAppleHeader(jhdrSize, jhdrSize, blhdrSize, jhdrSize);
        }

        std::int32_t Journal::replay()
        {
            if (m_mode == JournalMode::Disabled)
            {
                return kFsOk;
            }
            if (m_mode == JournalMode::Apple)
            {
                return replayApple();
            }
            return replayJnl2();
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
            if (!m_inTransaction || data == nullptr || m_mode == JournalMode::Disabled)
            {
                return kFsErrInvalid;
            }

            if (len == 0 || len > m_io->blockSize())
            {
                return kFsErrInvalid;
            }

            if (m_entryCount >= kMaxJournalEntries)
            {
                return kFsErrNoSpace;
            }

            if (m_mode == JournalMode::Jnl2)
            {
                if (m_entryCount + 1 >= m_journalBlockCount)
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
            }
            else
            {
                // Apple: stage into journal buffer after reserved blhdr region.
                // Layout while building: [jhdr][blhdr][block0][block1]...
                const std::uint64_t dataOff =
                    kAppleJnlHdrSize + kAppleBlhdrSize +
                    static_cast<std::uint64_t>(m_entryCount) * m_io->blockSize();
                if (dataOff + m_io->blockSize() > m_appleSize)
                {
                    return kFsErrNoSpace;
                }

                std::memset(m_staging, 0, m_io->blockSize());
                std::memcpy(m_staging, data, len);
                const std::int32_t wr =
                    m_io->writeBytes(m_appleOffset + dataOff, m_staging, m_io->blockSize());
                if (wr != kFsOk)
                {
                    return wr;
                }
            }

            m_entryAbns[m_entryCount++] = abn;
            return kFsOk;
        }

        std::int32_t Journal::readLoggedBlock(std::uint32_t abn, std::uint8_t *out, bool &found)
        {
            found = false;
            if (!m_inTransaction || out == nullptr || m_io == nullptr ||
                m_mode == JournalMode::Disabled || m_entryCount == 0)
            {
                return kFsOk;
            }

            std::int32_t idx = -1;
            for (std::uint32_t i = 0; i < m_entryCount; ++i)
            {
                if (m_entryAbns[i] == abn)
                {
                    idx = static_cast<std::int32_t>(i);
                }
            }
            if (idx < 0)
            {
                return kFsOk;
            }

            found = true;
            if (m_mode == JournalMode::Jnl2)
            {
                return m_io->readBlock(m_journalStartAbn + 1 + static_cast<std::uint32_t>(idx), out,
                                       m_io->blockSize());
            }

            const std::uint64_t dataOff = kAppleJnlHdrSize + kAppleBlhdrSize +
                                          static_cast<std::uint64_t>(idx) * m_io->blockSize();
            return m_io->readBytes(m_appleOffset + dataOff, out, m_io->blockSize());
        }

        std::int32_t Journal::writeJournalArea()
        {
            if (m_staging == nullptr || m_io == nullptr || m_mode != JournalMode::Jnl2)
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

        std::int32_t Journal::writeAppleTransaction()
        {
            // Single block_list_header + data already staged by logBlock.
            const std::uint32_t numBlocks = m_entryCount + 1;  // + dummy slot
            const std::uint32_t dataBytes = m_entryCount * m_io->blockSize();
            const std::uint32_t bytesUsed = kAppleBlhdrSize + dataBytes;
            const std::uint64_t start = kAppleJnlHdrSize;
            const std::uint64_t end = start + bytesUsed;
            if (end > m_appleSize)
            {
                return kFsErrNoSpace;
            }

            std::memset(m_staging, 0, kAppleBlhdrSize);
            const std::uint16_t maxBlocks =
                static_cast<std::uint16_t>((kAppleBlhdrSize - kBlhdrBinfoOffset) / kBlockInfoSize);
            storeBe16(m_staging + kBlhdrMaxBlocksOffset, maxBlocks);
            storeBe16(m_staging + kBlhdrNumBlocksOffset, static_cast<std::uint16_t>(numBlocks));
            storeBe32(m_staging + kBlhdrBytesUsedOffset, bytesUsed);
            storeBe32(m_staging + kBlhdrChecksumOffset, 0);
            storeBe32(m_staging + kBlhdrPadOffset, 0);

            // binfo[0]: chain next = 0 (no additional block lists).
            storeBe64(m_staging + kBlhdrBinfoOffset, 0);
            storeBe32(m_staging + kBlhdrBinfoOffset + 8, 0);

            for (std::uint32_t i = 0; i < m_entryCount; ++i)
            {
                std::uint8_t *bi = m_staging + kBlhdrBinfoOffset + (i + 1) * kBlockInfoSize;
                const std::uint64_t sector =
                    static_cast<std::uint64_t>(m_entryAbns[i]) * (m_io->blockSize() / kSectorSize);
                storeBe64(bi, sector);
                storeBe32(bi + 8, m_io->blockSize());
            }

            storeBe32(m_staging + kBlhdrChecksumOffset, 0);
            const std::uint32_t ck = appleChecksum(m_staging, kAppleBlhdrSize);
            storeBe32(m_staging + kBlhdrChecksumOffset, ck);

            const std::int32_t wb =
                m_io->writeBytes(m_appleOffset + start, m_staging, kAppleBlhdrSize);
            if (wb != kFsOk)
            {
                return wb;
            }

            // Publish dirty range: start != end. This transaction was just
            // written in ms-os's own shape (the blhdr above is always
            // kAppleBlhdrSize), so the header's declared geometry legitimately
            // becomes ms-os's own constants here, regardless of what a prior
            // foreign transaction's geometry might have been.
            return writeAppleHeader(start, end, kAppleBlhdrSize, kAppleJnlHdrSize);
        }

        std::int32_t Journal::commitApple()
        {
            const std::int32_t wt = writeAppleTransaction();
            if (wt != kFsOk)
            {
                return wt;
            }

            if (m_injectFail)
            {
                m_inTransaction = false;
                return kFsErrIo;
            }

            std::uint64_t start = 0;
            std::uint64_t end = 0;
            std::uint32_t blhdrSize = 0;
            std::uint32_t jhdrSize = 0;
            bool littleEndian = false;
            const std::int32_t rh = readAppleHeader(start, end, blhdrSize, jhdrSize, littleEndian);
            if (rh != kFsOk)
            {
                return rh;
            }

            const std::int32_t ar =
                applyAppleTransaction(start, end, blhdrSize, jhdrSize, littleEndian);
            if (ar != kFsOk)
            {
                return ar;
            }

            m_inTransaction = false;
            m_entryCount = 0;
            // Marking clean after applying the transaction writeAppleTransaction()
            // just published -- preserve the geometry readAppleHeader() read
            // back above (which, for this call path, is ms-os's own constants
            // since writeAppleTransaction() just wrote them).
            return writeAppleHeader(jhdrSize, jhdrSize, blhdrSize, jhdrSize);
        }

        std::int32_t Journal::commit()
        {
            if (!m_inTransaction)
            {
                return kFsErrInvalid;
            }

            if (m_mode == JournalMode::Disabled || m_entryCount == 0)
            {
                m_inTransaction = false;
                m_entryCount = 0;
                return kFsOk;
            }

            if (m_mode == JournalMode::Apple)
            {
                return commitApple();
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

            auto &data = fsIoScratch();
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
