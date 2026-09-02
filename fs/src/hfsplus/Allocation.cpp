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

            m_bits.fill(0);
            const std::uint32_t toRead = bytesNeeded;
            const std::int32_t rc = ExtentMap::readFork(*m_io, *m_fork, 0, m_bits.data(), toRead);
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

            const std::uint32_t bytesNeeded = (m_totalBlocks + 7) / 8;
            m_fork->logicalSize = bytesNeeded;
            m_fork->totalBlocks = (bytesNeeded + m_io->blockSize() - 1) / m_io->blockSize();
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
