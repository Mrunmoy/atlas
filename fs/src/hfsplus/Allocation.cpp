#include "fs/hfsplus/Allocation.h"

#include "fs/hfsplus/Extents.h"

#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        void AllocationBitmap::bind(BlockIo *io, ForkData *fork, std::uint32_t totalBlocks)
        {
            m_io = io;
            m_fork = fork;
            m_journal = nullptr;
            m_totalBlocks = totalBlocks;
            m_windowIndex = 0;
            m_windowValid = false;
            m_windowDirty = false;
            m_window.fill(0);
        }

        std::int32_t AllocationBitmap::flushWindow()
        {
            if (!m_windowValid || !m_windowDirty)
            {
                return kFsOk;
            }
            if (m_io == nullptr || m_fork == nullptr)
            {
                return kFsErrInvalid;
            }

            const std::uint64_t off =
                static_cast<std::uint64_t>(m_windowIndex) * kBitmapWindowBytes;

            if (m_journal != nullptr && m_journal->enabled() && m_journal->inTransaction())
            {
                const std::uint32_t blockSize = m_io->blockSize();
                if (blockSize == 0 || (kBitmapWindowBytes % blockSize) != 0)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t blocksPerWindow = kBitmapWindowBytes / blockSize;
                const std::uint32_t firstLogical = static_cast<std::uint32_t>(off / blockSize);
                for (std::uint32_t i = 0; i < blocksPerWindow; ++i)
                {
                    std::uint32_t phys = 0;
                    const std::int32_t rr = ExtentMap::resolve(*m_fork, firstLogical + i, phys);
                    if (rr != kFsOk)
                    {
                        return rr;
                    }
                    const std::int32_t lr =
                        m_journal->logBlock(phys, m_window.data() + i * blockSize, blockSize);
                    if (lr != kFsOk)
                    {
                        return lr;
                    }
                }
                // Defer home-fork writes until Journal::commit(); RAM window stays
                // authoritative for subsequent lookups in this transaction.
                m_windowDirty = false;
                return kFsOk;
            }

            const std::int32_t rc =
                ExtentMap::writeFork(*m_io, *m_fork, off, m_window.data(), kBitmapWindowBytes);
            if (rc != kFsOk)
            {
                return rc;
            }
            m_windowDirty = false;
            return kFsOk;
        }

        std::int32_t AllocationBitmap::ensureWindow(std::uint32_t abn)
        {
            if (m_io == nullptr || m_fork == nullptr || abn >= m_totalBlocks)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t byte = abn / 8;
            const std::uint32_t index = byte / kBitmapWindowBytes;
            if (m_windowValid && index == m_windowIndex)
            {
                return kFsOk;
            }

            const std::int32_t fr = flushWindow();
            if (fr != kFsOk)
            {
                return fr;
            }

            m_window.fill(0);
            const std::uint64_t off = static_cast<std::uint64_t>(index) * kBitmapWindowBytes;
            const std::uint32_t bytesNeeded = (m_totalBlocks + 7) / 8;
            if (off < bytesNeeded)
            {
                std::uint32_t toRead = kBitmapWindowBytes;
                if (off + toRead > bytesNeeded)
                {
                    toRead = static_cast<std::uint32_t>(bytesNeeded - off);
                }
                const std::int32_t rr =
                    ExtentMap::readFork(*m_io, *m_fork, off, m_window.data(), toRead);
                if (rr != kFsOk)
                {
                    m_windowValid = false;
                    return rr;
                }

                if (m_journal != nullptr && m_journal->enabled() && m_journal->inTransaction())
                {
                    const std::uint32_t blockSize = m_io->blockSize();
                    if (blockSize == 0 || (kBitmapWindowBytes % blockSize) != 0)
                    {
                        m_windowValid = false;
                        return kFsErrCorrupt;
                    }
                    // Overlay journaled home blocks that intersect the bytes we
                    // read. The final allocation-file window may be shorter than
                    // one device block (toRead % blockSize != 0); that is normal.
                    const std::uint32_t blocksPerWindow = kBitmapWindowBytes / blockSize;
                    const std::uint32_t firstLogical = static_cast<std::uint32_t>(off / blockSize);
                    for (std::uint32_t i = 0; i < blocksPerWindow; ++i)
                    {
                        if (i * blockSize >= toRead)
                        {
                            break;
                        }
                        std::uint32_t phys = 0;
                        const std::int32_t er = ExtentMap::resolve(*m_fork, firstLogical + i, phys);
                        if (er != kFsOk)
                        {
                            m_windowValid = false;
                            return er;
                        }
                        bool found = false;
                        const std::int32_t lr = m_journal->readLoggedBlock(
                            phys, m_window.data() + i * blockSize, found);
                        if (lr != kFsOk)
                        {
                            m_windowValid = false;
                            return lr;
                        }
                    }
                }
            }

            m_windowIndex = index;
            m_windowValid = true;
            m_windowDirty = false;
            return kFsOk;
        }

        bool AllocationBitmap::isFree(std::uint32_t abn)
        {
            if (ensureWindow(abn) != kFsOk)
            {
                return false;
            }

            const std::uint32_t byte = abn / 8;
            const std::uint32_t local = byte - m_windowIndex * kBitmapWindowBytes;
            const std::uint8_t mask = static_cast<std::uint8_t>(1u << (7 - (abn % 8)));
            return (m_window[local] & mask) == 0;
        }

        bool AllocationBitmap::isUsed(std::uint32_t abn)
        {
            if (abn >= m_totalBlocks || ensureWindow(abn) != kFsOk)
            {
                return false;
            }
            return !isFree(abn);
        }

        std::int32_t AllocationBitmap::setBit(std::uint32_t abn, bool used)
        {
            const std::int32_t er = ensureWindow(abn);
            if (er != kFsOk)
            {
                return er;
            }

            const std::uint32_t byte = abn / 8;
            const std::uint32_t local = byte - m_windowIndex * kBitmapWindowBytes;
            const std::uint8_t mask = static_cast<std::uint8_t>(1u << (7 - (abn % 8)));
            if (used)
            {
                m_window[local] |= mask;
            }
            else
            {
                m_window[local] &= static_cast<std::uint8_t>(~mask);
            }
            m_windowDirty = true;
            return kFsOk;
        }

        std::int32_t AllocationBitmap::load()
        {
            if (m_io == nullptr || m_fork == nullptr)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t bytesNeeded = (m_totalBlocks + 7) / 8;
            const std::uint64_t forkBytes =
                static_cast<std::uint64_t>(m_fork->totalBlocks) * m_io->blockSize();
            if (forkBytes < bytesNeeded)
            {
                return kFsErrCorrupt;
            }

            const std::int32_t fr = flushWindow();
            if (fr != kFsOk)
            {
                return fr;
            }
            m_windowValid = false;
            m_windowDirty = false;
            return kFsOk;
        }

        std::int32_t AllocationBitmap::flush()
        {
            return flushWindow();
        }

        void AllocationBitmap::discardWindow()
        {
            m_windowValid = false;
            m_windowDirty = false;
        }

        std::int32_t AllocationBitmap::zeroAll()
        {
            if (m_io == nullptr || m_fork == nullptr)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t bytesNeeded = (m_totalBlocks + 7) / 8;
            const std::uint32_t blockSize = m_io->blockSize();
            const std::uint32_t blocksNeeded = (bytesNeeded + blockSize - 1) / blockSize;
            if (m_fork->totalBlocks < blocksNeeded)
            {
                return kFsErrNoSpace;
            }

            m_fork->logicalSize = static_cast<std::uint64_t>(m_fork->totalBlocks) * blockSize;

            std::array<std::uint8_t, kBitmapWindowBytes> zero{};
            std::uint64_t off = 0;
            while (off < bytesNeeded)
            {
                std::uint32_t n = kBitmapWindowBytes;
                if (off + n > bytesNeeded)
                {
                    n = static_cast<std::uint32_t>(bytesNeeded - off);
                }
                const std::int32_t wr = ExtentMap::writeFork(*m_io, *m_fork, off, zero.data(), n);
                if (wr != kFsOk)
                {
                    return wr;
                }
                off += n;
            }

            m_windowValid = false;
            m_windowDirty = false;
            return kFsOk;
        }

        std::int32_t AllocationBitmap::findFree(std::uint32_t count, std::uint32_t hint,
                                                std::uint32_t &outStart)
        {
            if (count == 0 || m_totalBlocks == 0)
            {
                return kFsErrInvalid;
            }

            if (hint >= m_totalBlocks)
            {
                hint = 0;
            }

            for (std::uint32_t start = hint; start + count <= m_totalBlocks; ++start)
            {
                bool ok = true;
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    if (!isFree(start + i))
                    {
                        ok = false;
                        break;
                    }
                }
                if (ok)
                {
                    outStart = start;
                    return kFsOk;
                }
            }

            for (std::uint32_t start = 0; start < hint && start + count <= m_totalBlocks; ++start)
            {
                bool ok = true;
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    if (!isFree(start + i))
                    {
                        ok = false;
                        break;
                    }
                }
                if (ok)
                {
                    outStart = start;
                    return kFsOk;
                }
            }

            return kFsErrDiskFull;
        }

        std::int32_t AllocationBitmap::setRange(std::uint32_t start, std::uint32_t count)
        {
            if (count > m_totalBlocks || start > m_totalBlocks - count)
            {
                return kFsErrInvalid;
            }

            for (std::uint32_t i = 0; i < count; ++i)
            {
                const std::int32_t rc = setBit(start + i, true);
                if (rc != kFsOk)
                {
                    return rc;
                }
            }
            return kFsOk;
        }

        std::int32_t AllocationBitmap::clearRange(std::uint32_t start, std::uint32_t count)
        {
            if (count > m_totalBlocks || start > m_totalBlocks - count)
            {
                return kFsErrInvalid;
            }

            for (std::uint32_t i = 0; i < count; ++i)
            {
                const std::int32_t rc = setBit(start + i, false);
                if (rc != kFsOk)
                {
                    return rc;
                }
            }
            return kFsOk;
        }

        std::uint32_t AllocationBitmap::freeCount()
        {
            std::uint32_t used = 0;
            for (std::uint32_t abn = 0; abn < m_totalBlocks; ++abn)
            {
                if (!isFree(abn))
                {
                    ++used;
                }
            }
            return m_totalBlocks - used;
        }

    }  // namespace hfsplus
}  // namespace fs
