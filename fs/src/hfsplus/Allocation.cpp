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
            m_totalBlocks = totalBlocks;
            m_bits.fill(0);
        }

        bool AllocationBitmap::isFree(std::uint32_t abn) const
        {
            if (abn >= m_totalBlocks)
            {
                return false;
            }

            const std::uint32_t byte = abn / 8;
            const std::uint8_t mask = static_cast<std::uint8_t>(1u << (7 - (abn % 8)));
            return (m_bits[byte] & mask) == 0;
        }

        void AllocationBitmap::setBit(std::uint32_t abn, bool used)
        {
            if (abn >= m_totalBlocks)
            {
                return;
            }

            const std::uint32_t byte = abn / 8;
            const std::uint8_t mask = static_cast<std::uint8_t>(1u << (7 - (abn % 8)));
            if (used)
            {
                m_bits[byte] |= mask;
            }
            else
            {
                m_bits[byte] &= static_cast<std::uint8_t>(~mask);
            }
        }

        std::int32_t AllocationBitmap::load()
        {
            if (m_io == nullptr || m_fork == nullptr)
            {
                return kFsErrInvalid;
            }

            if (m_totalBlocks > kMaxBitmapBlocks)
            {
                return kFsErrInvalid;
            }

            const std::uint32_t bytesNeeded = (m_totalBlocks + 7) / 8;
            if (bytesNeeded > kBitmapBytes)
            {
                return kFsErrInvalid;
            }

            const std::uint64_t forkBytes =
                static_cast<std::uint64_t>(m_fork->totalBlocks) * m_io->blockSize();
            if (forkBytes < bytesNeeded)
            {
                return kFsErrCorrupt;
            }

            m_bits.fill(0);
            const std::int32_t rc =
                ExtentMap::readFork(*m_io, *m_fork, 0, m_bits.data(), bytesNeeded);
            if (rc != kFsOk)
            {
                return rc;
            }

            return kFsOk;
        }

        std::int32_t AllocationBitmap::flush()
        {
            if (m_io == nullptr || m_fork == nullptr)
            {
                return kFsErrInvalid;
            }

            if (m_totalBlocks > kMaxBitmapBlocks)
            {
                return kFsErrInvalid;
            }

            // The fork geometry is fixed at format time; shrinking it here would
            // leave allocated-but-unreferenced blocks that fsck_hfs flags.
            const std::uint32_t bytesNeeded = (m_totalBlocks + 7) / 8;
            const std::uint32_t blockSize = m_io->blockSize();
            const std::uint32_t blocksNeeded = (bytesNeeded + blockSize - 1) / blockSize;
            if (m_fork->totalBlocks < blocksNeeded)
            {
                return kFsErrNoSpace;
            }

            m_fork->logicalSize = static_cast<std::uint64_t>(m_fork->totalBlocks) * blockSize;
            return ExtentMap::writeFork(*m_io, *m_fork, 0, m_bits.data(), bytesNeeded);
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
            if (start + count > m_totalBlocks)
            {
                return kFsErrInvalid;
            }

            for (std::uint32_t i = 0; i < count; ++i)
            {
                setBit(start + i, true);
            }

            return kFsOk;
        }

        std::int32_t AllocationBitmap::clearRange(std::uint32_t start, std::uint32_t count)
        {
            if (start + count > m_totalBlocks)
            {
                return kFsErrInvalid;
            }

            for (std::uint32_t i = 0; i < count; ++i)
            {
                setBit(start + i, false);
            }

            return kFsOk;
        }

        std::uint32_t AllocationBitmap::freeCount() const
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
