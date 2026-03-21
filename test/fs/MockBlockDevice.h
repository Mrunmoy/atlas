#pragma once

// In-memory block device for testing the FAT filesystem driver.
//
// Simulates a small SD card with configurable sector count.
// Can inject I/O errors for error-path testing.

#include "fs/Fat.h"

#include <cstring>
#include <vector>

namespace test
{
    // Maximum sectors for the test device (default: 2048 = 1MB)
    // 16384 sectors = 8MB: large enough for FAT16 (>4085 data clusters)
    static constexpr std::uint32_t kDefaultTestSectors = 16384;

    struct MockBlockDeviceState
    {
        std::vector<std::uint8_t> storage;
        std::uint32_t sectorCount;
        std::int32_t readErrorAt;    // Inject read error at this sector (-1 = none)
        std::int32_t writeErrorAt;   // Inject write error at this sector (-1 = none)
        std::uint32_t readCount;
        std::uint32_t writeCount;
    };

    inline MockBlockDeviceState g_mockDisk;

    inline void initMockDisk(std::uint32_t sectors = kDefaultTestSectors)
    {
        g_mockDisk.storage.resize(sectors * fs::kSectorSize, 0);
        g_mockDisk.sectorCount = sectors;
        g_mockDisk.readErrorAt = -1;
        g_mockDisk.writeErrorAt = -1;
        g_mockDisk.readCount = 0;
        g_mockDisk.writeCount = 0;
    }

    inline std::int32_t mockRead(std::uint32_t sector, std::uint8_t *buf,
                                 std::uint32_t count)
    {
        ++g_mockDisk.readCount;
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

    inline std::int32_t mockWrite(std::uint32_t sector, const std::uint8_t *buf,
                                  std::uint32_t count)
    {
        ++g_mockDisk.writeCount;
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
                        buf + i * fs::kSectorSize,
                        fs::kSectorSize);
        }
        return 0;
    }

    inline std::uint32_t mockSectorCount()
    {
        return g_mockDisk.sectorCount;
    }

    inline fs::BlockDevice g_mockBlockDev = {
        mockRead,
        mockWrite,
        mockSectorCount,
        nullptr
    };

}  // namespace test
