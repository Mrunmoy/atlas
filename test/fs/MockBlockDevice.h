#pragma once

// In-memory block device for testing the FAT filesystem driver.
//
// Simulates a small SD card with configurable sector count.
// Can inject I/O errors for error-path testing.

#include "fs/Fat.h"

#include <vector>

namespace test
{
    // Default test device size: 16384 sectors = 8MB, large enough for FAT16
    // (>4085 data clusters).
    static constexpr std::uint32_t kDefaultTestSectors = 16384;

    struct MockBlockDeviceState
    {
        std::vector<std::uint8_t> storage;
        std::uint32_t sectorCount;
        std::int32_t readErrorAt;   // Inject read error at this sector (-1 = none)
        std::int32_t writeErrorAt;  // Inject write error at this sector (-1 = none)
        bool failAllWrites;
        std::uint32_t readCount;
        std::uint32_t writeCount;
    };

    extern MockBlockDeviceState g_mockDisk;

    void initMockDisk(std::uint32_t sectors = kDefaultTestSectors);

    std::int32_t mockRead(std::uint32_t sector, std::uint8_t *buf, std::uint32_t count);

    std::int32_t mockWrite(std::uint32_t sector, const std::uint8_t *buf, std::uint32_t count);

    std::uint32_t mockSectorCount();

    extern fs::BlockDevice g_mockBlockDev;

}  // namespace test
