#include "fs/hfsplus/Extents.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        std::int32_t ExtentMap::resolve(const ForkData &fork, std::uint32_t logicalBlock,
                                        std::uint32_t &physicalAbn)
        {
            std::uint32_t remaining = logicalBlock;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                if (fork.extents[i].blockCount == 0)
                {
                    break;
                }

                if (remaining < fork.extents[i].blockCount)
                {
                    physicalAbn = fork.extents[i].startBlock + remaining;
                    return kFsOk;
                }
                remaining -= fork.extents[i].blockCount;
            }
            return kFsErrInvalid;
        }

        std::int32_t ExtentMap::readFork(BlockIo &io, const ForkData &fork,
                                         std::uint64_t byteOffset, std::uint8_t *buf,
                                         std::uint32_t len)
        {
            if (buf == nullptr)
            {
                return kFsErrInvalid;
            }

            if (len == 0)
            {
                return kFsOk;
            }

            const std::uint32_t blockSize = io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = byteOffset + done;
                const std::uint32_t logicalBlock = static_cast<std::uint32_t>(abs / blockSize);
                const std::uint32_t offsetInBlock = static_cast<std::uint32_t>(abs % blockSize);
                const std::uint32_t chunk = std::min(blockSize - offsetInBlock, len - done);

                std::uint32_t abn = 0;
                const std::int32_t rc = resolve(fork, logicalBlock, abn);
                if (rc != kFsOk)
                {
                    return rc;
                }

                if (offsetInBlock == 0 && chunk == blockSize)
                {
                    const std::int32_t br = io.readBlock(abn, buf + done, blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                }
                else
                {
                    std::array<std::uint8_t, kMaxAllocationBlockSize> scratch{};
                    const std::int32_t br = io.readBlock(abn, scratch.data(), blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(buf + done, scratch.data() + offsetInBlock, chunk);
                }
                done += chunk;
            }
            return kFsOk;
        }

        std::int32_t ExtentMap::writeFork(BlockIo &io, ForkData &fork, std::uint64_t byteOffset,
                                          const std::uint8_t *buf, std::uint32_t len)
        {
            if (buf == nullptr)
            {
                return kFsErrInvalid;
            }

            if (len == 0)
            {
                return kFsOk;
            }

            const std::uint32_t blockSize = io.blockSize();
            std::uint32_t done = 0;
            while (done < len)
            {
                const std::uint64_t abs = byteOffset + done;
                const std::uint32_t logicalBlock = static_cast<std::uint32_t>(abs / blockSize);
                const std::uint32_t offsetInBlock = static_cast<std::uint32_t>(abs % blockSize);
                const std::uint32_t chunk = std::min(blockSize - offsetInBlock, len - done);

                std::uint32_t abn = 0;
                const std::int32_t rc = resolve(fork, logicalBlock, abn);
                if (rc != kFsOk)
                {
                    return rc;
                }

                if (offsetInBlock == 0 && chunk == blockSize)
                {
                    const std::int32_t bw = io.writeBlock(abn, buf + done, blockSize);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                else
                {
                    std::array<std::uint8_t, kMaxAllocationBlockSize> scratch{};
                    const std::int32_t br = io.readBlock(abn, scratch.data(), blockSize);
                    if (br != kFsOk)
                    {
                        return br;
                    }
                    std::memcpy(scratch.data() + offsetInBlock, buf + done, chunk);
                    const std::int32_t bw = io.writeBlock(abn, scratch.data(), blockSize);
                    if (bw != kFsOk)
                    {
                        return bw;
                    }
                }
                done += chunk;
            }

            const std::uint64_t end = byteOffset + len;
            if (end > fork.logicalSize)
            {
                fork.logicalSize = end;
            }
            return kFsOk;
        }

        std::int32_t ExtentMap::appendExtent(ForkData &fork, std::uint32_t startAbn,
                                             std::uint32_t blockCount)
        {
            if (blockCount == 0)
            {
                return kFsOk;
            }

            // Prefer extending the last populated extent when allocation is contiguous.
            std::int32_t last = -1;
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                if (fork.extents[i].blockCount == 0)
                {
                    break;
                }
                last = static_cast<std::int32_t>(i);
            }

            if (last >= 0)
            {
                Extent &prev = fork.extents[static_cast<std::uint32_t>(last)];
                if (prev.startBlock + prev.blockCount == startAbn)
                {
                    prev.blockCount += blockCount;
                    fork.totalBlocks += blockCount;
                    return kFsOk;
                }
            }

            if (last + 1 < 8)
            {
                const std::uint32_t slot = static_cast<std::uint32_t>(last + 1);
                fork.extents[slot].startBlock = startAbn;
                fork.extents[slot].blockCount = blockCount;
                fork.totalBlocks += blockCount;
                return kFsOk;
            }

            return kFsErrNoSpace;
        }

    }  // namespace hfsplus
}  // namespace fs
