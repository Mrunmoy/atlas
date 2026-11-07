// Mock SDIO implementation for fs tests (CrashDumpStorage).
// This replaces hal/src/stm32f407zgt6/Sdio.cpp for the fs test binary.

#include "hal/Sdio.h"

#include <cstring>
#include <vector>

namespace
{
    static constexpr std::uint32_t kSectorSize = 512;
    static constexpr std::uint32_t kMockSectors = 4096;

    std::vector<std::uint8_t> &diskStorage()
    {
        static std::vector<std::uint8_t> storage(kMockSectors * kSectorSize, 0);
        return storage;
    }

    bool g_initDone = false;
    std::int32_t g_readErrorAt = -1;
    std::int32_t g_writeErrorAt = -1;
    hal::SdioTransferMode g_mode = hal::SdioTransferMode::Poll;
    std::uint32_t g_dmaFallback = 0;
}  // namespace

namespace test
{
    void setMockSdioReadErrorAt(std::int32_t block)
    {
        g_readErrorAt = block;
    }

    void setMockSdioWriteErrorAt(std::int32_t block)
    {
        g_writeErrorAt = block;
    }
}  // namespace test

namespace hal
{
    SdioError sdioInit()
    {
        diskStorage().assign(kMockSectors * kSectorSize, 0);
        g_initDone = true;
        g_readErrorAt = -1;
        g_writeErrorAt = -1;
        return SdioError::Ok;
    }

    SdioError sdioReadBlock(std::uint32_t block, std::uint8_t *buf)
    {
        if (!g_initDone || block >= kMockSectors || buf == nullptr ||
            static_cast<std::int32_t>(block) == g_readErrorAt)
        {
            return SdioError::ReadError;
        }
        std::memcpy(buf, diskStorage().data() + block * kSectorSize, kSectorSize);
        return SdioError::Ok;
    }

    SdioError sdioWriteBlock(std::uint32_t block, const std::uint8_t *buf)
    {
        if (!g_initDone || block >= kMockSectors || buf == nullptr ||
            static_cast<std::int32_t>(block) == g_writeErrorAt)
        {
            return SdioError::WriteError;
        }
        std::memcpy(diskStorage().data() + block * kSectorSize, buf, kSectorSize);
        return SdioError::Ok;
    }

    SdioError sdioReadBlocks(std::uint32_t block, std::uint8_t *buf, std::uint32_t count)
    {
        if (buf == nullptr && count > 0)
        {
            return SdioError::ReadError;
        }

        for (std::uint32_t i = 0; i < count; ++i)
        {
            SdioError err = sdioReadBlock(block + i, buf + i * kSectorSize);
            if (err != SdioError::Ok)
            {
                return err;
            }
        }
        return SdioError::Ok;
    }

    SdioError sdioWriteBlocks(std::uint32_t block, const std::uint8_t *buf, std::uint32_t count)
    {
        if (buf == nullptr && count > 0)
        {
            return SdioError::WriteError;
        }

        for (std::uint32_t i = 0; i < count; ++i)
        {
            SdioError err = sdioWriteBlock(block + i, buf + i * kSectorSize);
            if (err != SdioError::Ok)
            {
                return err;
            }
        }
        return SdioError::Ok;
    }

    SdioError sdioGetCardInfo(SdioCardInfo &info)
    {
        info.rca = 0x1234;
        info.blockCount = kMockSectors;
        info.blockSize = kSectorSize;
        info.highCapacity = true;
        return SdioError::Ok;
    }

    bool sdioIsCardPresent()
    {
        return true;
    }

    void sdioSetTransferMode(SdioTransferMode mode)
    {
        g_mode = mode;
    }

    SdioTransferMode sdioGetTransferMode()
    {
        return g_mode;
    }

    std::uint32_t sdioDmaFallbackCount()
    {
        return g_dmaFallback;
    }

}  // namespace hal

#include "hal/SdSpi.h"

namespace hal
{
    SdioError sdSpiInit()
    {
        return sdioInit();
    }

    SdioError sdSpiReadBlock(std::uint32_t block, std::uint8_t *buf)
    {
        return sdioReadBlock(block, buf);
    }

    SdioError sdSpiWriteBlock(std::uint32_t block, const std::uint8_t *buf)
    {
        return sdioWriteBlock(block, buf);
    }

    SdioError sdSpiReadBlocks(std::uint32_t block, std::uint8_t *buf, std::uint32_t count)
    {
        return sdioReadBlocks(block, buf, count);
    }

    SdioError sdSpiWriteBlocks(std::uint32_t block, const std::uint8_t *buf, std::uint32_t count)
    {
        return sdioWriteBlocks(block, buf, count);
    }

    SdioError sdSpiGetCardInfo(SdioCardInfo &info)
    {
        return sdioGetCardInfo(info);
    }

    bool sdSpiIsCardPresent()
    {
        return sdioIsCardPresent();
    }

    std::uint8_t sdSpiDebugLastCmd0R1()
    {
        return 0x01;
    }

}  // namespace hal
