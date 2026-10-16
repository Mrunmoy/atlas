#include "MockBlockDevice.h"

#include <cstring>

namespace test
{
    MockBlockDeviceState g_mockDisk;

    void initMockDisk(std::uint32_t sectors)
    {
        g_mockDisk.storage.assign(sectors * fs::kSectorSize, 0);
        g_mockDisk.sectorCount = sectors;
        g_mockDisk.readErrorAt = -1;
        g_mockDisk.writeErrorAt = -1;
        g_mockDisk.failAllWrites = false;
        g_mockDisk.readCount = 0;
        g_mockDisk.writeCount = 0;
    }

    std::int32_t mockRead(std::uint32_t sector, std::uint8_t *buf, std::uint32_t count)
    {
        ++g_mockDisk.readCount;
        if (buf == nullptr && count > 0)
        {
            return -1;
        }

        for (std::uint32_t i = 0; i < count; ++i)
        {
            if (static_cast<std::int32_t>(sector + i) == g_mockDisk.readErrorAt)
            {
                return -1;
            }
            if (sector + i >= g_mockDisk.sectorCount)
            {
                return -1;
            }
            std::memcpy(buf + i * fs::kSectorSize,
                        g_mockDisk.storage.data() + (sector + i) * fs::kSectorSize,
                        fs::kSectorSize);
        }
        return 0;
    }

    std::int32_t mockWrite(std::uint32_t sector, const std::uint8_t *buf, std::uint32_t count)
    {
        ++g_mockDisk.writeCount;
        if (g_mockDisk.failAllWrites)
        {
            return -1;
        }
        if (buf == nullptr && count > 0)
        {
            return -1;
        }

        for (std::uint32_t i = 0; i < count; ++i)
        {
            if (static_cast<std::int32_t>(sector + i) == g_mockDisk.writeErrorAt)
            {
                return -1;
            }
            if (sector + i >= g_mockDisk.sectorCount)
            {
                return -1;
            }
            std::memcpy(g_mockDisk.storage.data() + (sector + i) * fs::kSectorSize,
                        buf + i * fs::kSectorSize, fs::kSectorSize);
        }
        return 0;
    }

    std::uint32_t mockSectorCount()
    {
        return g_mockDisk.sectorCount;
    }

    fs::BlockDevice g_mockBlockDev = {mockRead, mockWrite, mockSectorCount, nullptr};

}  // namespace test
