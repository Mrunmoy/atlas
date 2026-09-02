#pragma once

// Block I/O helper over fs::BlockDevice. Maps allocation blocks <-> sectors.
// Static sector scratch; no heap.

#include "fs/Types.h"
#include "fs/hfsplus/OnDisk.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        class BlockIo
        {
        public:
            void bind(BlockDevice *dev, std::uint32_t blockSize);

            BlockDevice *device() const
            {
                return m_dev;
            }

            std::uint32_t blockSize() const
            {
                return m_blockSize;
            }

            std::uint32_t sectorsPerBlock() const
            {
                return m_sectorsPerBlock;
            }

            std::int32_t readBlock(std::uint32_t abn, std::uint8_t *buf, std::uint32_t bytes);
            std::int32_t writeBlock(std::uint32_t abn, const std::uint8_t *buf,
                                    std::uint32_t bytes);
            std::int32_t readBytes(std::uint64_t byteOffset, std::uint8_t *buf, std::uint32_t len);
            std::int32_t writeBytes(std::uint64_t byteOffset, const std::uint8_t *buf,
                                    std::uint32_t len);

            std::uint8_t *sectorScratch()
            {
                return m_sector.data();
            }

        private:
            BlockDevice *m_dev = nullptr;
            std::uint32_t m_blockSize = kDefaultBlockSize;
            std::uint32_t m_sectorsPerBlock = kDefaultBlockSize / kSectorSize;
            std::array<std::uint8_t, kSectorSize> m_sector{};
        };

    }  // namespace hfsplus
}  // namespace fs
