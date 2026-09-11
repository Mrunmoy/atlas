#include "fs/hfsplus/BlockIo.h"

#include <algorithm>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        void BlockIo::bind(BlockDevice *dev, std::uint32_t blockSize, std::uint64_t volumeByteOffset)
        {
            m_dev = dev;
            m_blockSize = blockSize == 0 ? kDefaultBlockSize : blockSize;
            m_sectorsPerBlock = m_blockSize / kSectorSize;
            m_volumeByteOffset = volumeByteOffset;
            m_totalBlocks = 0;
            if (m_sectorsPerBlock == 0)
            {
                m_sectorsPerBlock = 1;
                m_blockSize = kSectorSize;
            }
        }

        std::int32_t BlockIo::readBytes(std::uint64_t byteOffset, std::uint8_t *buf,
                                        std::uint32_t len)
        {
            if (m_dev == nullptr || m_dev->read == nullptr || buf == nullptr)
            {
                return kFsErrInvalid;
            }

            if (len == 0)
            {
                return kFsOk;
            }

            if (m_totalBlocks != 0)
            {
                const std::uint64_t volumeBytes =
                    static_cast<std::uint64_t>(m_totalBlocks) * m_blockSize;
                if (byteOffset > volumeBytes || len > volumeBytes - byteOffset)
                {
                    return kFsErrCorrupt;
                }
            }

            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = m_volumeByteOffset + byteOffset + done;
                const std::uint32_t sector = static_cast<std::uint32_t>(abs / kSectorSize);
                const std::uint32_t offset = static_cast<std::uint32_t>(abs % kSectorSize);
                const std::uint32_t chunk = std::min(kSectorSize - offset, len - done);

                const std::int32_t rc = m_dev->read(sector, m_sector.data(), 1);
                if (rc != 0)
                {
                    return kFsErrIo;
                }
                std::memcpy(buf + done, m_sector.data() + offset, chunk);
                done += chunk;
            }
            return kFsOk;
        }

        std::int32_t BlockIo::writeBytes(std::uint64_t byteOffset, const std::uint8_t *buf,
                                         std::uint32_t len)
        {
            if (m_dev == nullptr || m_dev->write == nullptr || m_dev->read == nullptr ||
                buf == nullptr)
            {
                return kFsErrInvalid;
            }

            if (len == 0)
            {
                return kFsOk;
            }

            if (m_totalBlocks != 0)
            {
                const std::uint64_t volumeBytes =
                    static_cast<std::uint64_t>(m_totalBlocks) * m_blockSize;
                if (byteOffset > volumeBytes || len > volumeBytes - byteOffset)
                {
                    return kFsErrCorrupt;
                }
            }

            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = m_volumeByteOffset + byteOffset + done;
                const std::uint32_t sector = static_cast<std::uint32_t>(abs / kSectorSize);
                const std::uint32_t offset = static_cast<std::uint32_t>(abs % kSectorSize);
                const std::uint32_t chunk = std::min(kSectorSize - offset, len - done);

                if (offset != 0 || chunk != kSectorSize)
                {
                    const std::int32_t rc = m_dev->read(sector, m_sector.data(), 1);
                    if (rc != 0)
                    {
                        return kFsErrIo;
                    }
                }
                std::memcpy(m_sector.data() + offset, buf + done, chunk);
                const std::int32_t wc = m_dev->write(sector, m_sector.data(), 1);
                if (wc != 0)
                {
                    return kFsErrIo;
                }
                done += chunk;
            }
            return kFsOk;
        }

        std::int32_t BlockIo::readBlock(std::uint32_t abn, std::uint8_t *buf, std::uint32_t bytes)
        {
            const std::uint64_t off = static_cast<std::uint64_t>(abn) * m_blockSize;
            return readBytes(off, buf, bytes);
        }

        std::int32_t BlockIo::writeBlock(std::uint32_t abn, const std::uint8_t *buf,
                                         std::uint32_t bytes)
        {
            const std::uint64_t off = static_cast<std::uint64_t>(abn) * m_blockSize;
            return writeBytes(off, buf, bytes);
        }

    }  // namespace hfsplus
}  // namespace fs
