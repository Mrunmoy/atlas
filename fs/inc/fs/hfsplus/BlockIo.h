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
            // volumeByteOffset shifts all I/O (HFS wrapper unwrap / embedded HFS+).
            void bind(BlockDevice *dev, std::uint32_t blockSize, std::uint64_t volumeByteOffset = 0);

            // Caps every read/write to [0, totalBlocks*blockSize) once the volume
            // header's own block count is known (set after bind(), once decoded).
            // 0 (the default, and bind()'s reset value) means "not yet known /
            // unbounded" -- used only for the pre-mount header-bootstrap reads
            // that happen before totalBlocks itself has been read off disk.
            void setTotalBlocks(std::uint32_t totalBlocks)
            {
                m_totalBlocks = totalBlocks;
            }

            std::uint32_t totalBlocks() const
            {
                return m_totalBlocks;
            }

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

            std::uint64_t volumeByteOffset() const
            {
                return m_volumeByteOffset;
            }

            [[nodiscard]] std::int32_t readBlock(std::uint32_t abn, std::uint8_t *buf,
                                                 std::uint32_t bytes);
            [[nodiscard]] std::int32_t writeBlock(std::uint32_t abn, const std::uint8_t *buf,
                                                  std::uint32_t bytes);
            [[nodiscard]] std::int32_t readBytes(std::uint64_t byteOffset, std::uint8_t *buf,
                                                 std::uint32_t len);
            [[nodiscard]] std::int32_t writeBytes(std::uint64_t byteOffset, const std::uint8_t *buf,
                                                  std::uint32_t len);

            std::uint8_t *sectorScratch()
            {
                return m_sector.data();
            }

        private:
            BlockDevice *m_dev = nullptr;
            std::uint32_t m_blockSize = kDefaultBlockSize;
            std::uint32_t m_sectorsPerBlock = kDefaultBlockSize / kSectorSize;
            std::uint64_t m_volumeByteOffset = 0;
            std::uint32_t m_totalBlocks = 0;
            std::array<std::uint8_t, kSectorSize> m_sector{};
        };

    }  // namespace hfsplus
}  // namespace fs
