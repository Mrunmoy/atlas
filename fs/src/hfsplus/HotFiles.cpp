#include "fs/hfsplus/HotFiles.h"

#include "fs/hfsplus/Endian.h"

#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        void encodeHotFileKey(std::uint8_t forkType, std::uint32_t temperature,
                              std::uint32_t fileId, std::uint8_t *out10)
        {
            out10[0] = forkType;
            out10[1] = 0;
            storeBe32(out10 + 2, temperature);
            storeBe32(out10 + 6, fileId);
        }

        int hotFileKeyCompare(const std::uint8_t *a, std::uint16_t aLen, const std::uint8_t *b,
                              std::uint16_t bLen, void * /*ctx*/)
        {
            if (aLen < kHotFileKeyLength || bLen < kHotFileKeyLength)
            {
                if (aLen < bLen)
                {
                    return -1;
                }
                if (aLen > bLen)
                {
                    return 1;
                }
                return std::memcmp(a, b, aLen);
            }
            // Order: temperature, fileID, forkType (Apple hfc_comparekeys).
            const std::uint32_t at = loadBe32(a + 2);
            const std::uint32_t bt = loadBe32(b + 2);
            if (at < bt)
            {
                return -1;
            }
            if (at > bt)
            {
                return 1;
            }
            const std::uint32_t af = loadBe32(a + 6);
            const std::uint32_t bf = loadBe32(b + 6);
            if (af < bf)
            {
                return -1;
            }
            if (af > bf)
            {
                return 1;
            }
            if (a[0] < b[0])
            {
                return -1;
            }
            if (a[0] > b[0])
            {
                return 1;
            }
            return 0;
        }

        void encodeHotFilesInfo(const HotFilesInfo &info, std::uint8_t *out32)
        {
            storeBe32(out32 + 0, info.magic);
            storeBe32(out32 + 4, info.version);
            storeBe32(out32 + 8, info.duration);
            storeBe32(out32 + 12, info.timebase);
            storeBe32(out32 + 16, info.timeleft);
            storeBe32(out32 + 20, info.threshold);
            storeBe32(out32 + 24, info.maxFileCount);
            storeBe32(out32 + 28, info.reserved);
        }

        void decodeHotFilesInfo(const std::uint8_t *in32, HotFilesInfo &out)
        {
            out.magic = loadBe32(in32 + 0);
            out.version = loadBe32(in32 + 4);
            out.duration = loadBe32(in32 + 8);
            out.timebase = loadBe32(in32 + 12);
            out.timeleft = loadBe32(in32 + 16);
            out.threshold = loadBe32(in32 + 20);
            out.maxFileCount = loadBe32(in32 + 24);
            out.reserved = loadBe32(in32 + 28);
        }

    }  // namespace hfsplus
}  // namespace fs
