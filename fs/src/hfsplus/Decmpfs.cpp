#include "fs/hfsplus/Decmpfs.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/FsCcmScratch.h"

#include "MsosLzfseInflate.h"
#include "MsosLzvnInflate.h"
#include "MsosZlibInflate.h"

#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            void storeLe32(void *p, std::uint32_t v)
            {
                auto *b = static_cast<std::uint8_t *>(p);
                b[0] = static_cast<std::uint8_t>(v & 0xffu);
                b[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
                b[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
                b[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
            }

            void storeLe64(void *p, std::uint64_t v)
            {
                storeLe32(p, static_cast<std::uint32_t>(v & 0xffffffffu));
                storeLe32(static_cast<std::uint8_t *>(p) + 4,
                          static_cast<std::uint32_t>(v >> 32));
            }

            std::uint32_t readBe32(const std::uint8_t *p)
            {
                return (static_cast<std::uint32_t>(p[0]) << 24) |
                       (static_cast<std::uint32_t>(p[1]) << 16) |
                       (static_cast<std::uint32_t>(p[2]) << 8) |
                       static_cast<std::uint32_t>(p[3]);
            }

            std::int32_t inflateZlib(const std::uint8_t *src, std::uint32_t srcLen,
                                     std::uint8_t *dst, std::uint32_t dstMax,
                                     std::uint32_t want)
            {
                const size_t got = msos_zlib_inflate(src, srcLen, dst, dstMax);
                if (got == static_cast<size_t>(-1) || got != want)
                {
                    return kFsErrCorrupt;
                }
                return static_cast<std::int32_t>(want);
            }

            std::int32_t inflateLzvn(const std::uint8_t *src, std::uint32_t srcLen,
                                     std::uint8_t *dst, std::uint32_t want)
            {
                const size_t got = msos_lzvn_inflate(src, srcLen, dst, want);
                if (got == static_cast<size_t>(-1) || got != want)
                {
                    return kFsErrCorrupt;
                }
                return static_cast<std::int32_t>(want);
            }

            std::int32_t inflateLzfse(const std::uint8_t *src, std::uint32_t srcLen,
                                      std::uint8_t *dst, std::uint32_t dstMax,
                                      std::uint32_t want)
            {
                const size_t needScratch = msos_lzfse_scratch_size();
                if (needScratch > kFsCcmScratchSize)
                {
                    return kFsErrInvalid;
                }
                const size_t got = msos_lzfse_inflate(src, srcLen, dst, dstMax, g_fsCcmScratch,
                                                     needScratch);
                if (got == static_cast<size_t>(-1) || got != want)
                {
                    return kFsErrCorrupt;
                }
                return static_cast<std::int32_t>(want);
            }

            std::int32_t decodeZlibResource(const std::uint8_t *rsrc, std::uint32_t rsrcLen,
                                            std::uint32_t want, std::uint8_t *out)
            {
                if (rsrcLen < 16)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t headerSize = readBe32(rsrc);
                if (headerSize > rsrcLen || headerSize + 4u > rsrcLen)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t table = headerSize + 4u;
                if (table + 4u > rsrcLen)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t numBlocks = loadLe32(rsrc + table);
                if (numBlocks == 0 || numBlocks > 256u)
                {
                    return kFsErrCorrupt;
                }
                if (table + 4u + numBlocks * 8u > rsrcLen)
                {
                    return kFsErrCorrupt;
                }

                std::uint32_t produced = 0;
                for (std::uint32_t i = 0; i < numBlocks; ++i)
                {
                    if (produced >= want)
                    {
                        break;
                    }
                    const std::uint8_t *ent = rsrc + table + 4u + i * 8u;
                    const std::uint32_t off = loadLe32(ent);
                    const std::uint32_t sz = loadLe32(ent + 4);
                    if (off > rsrcLen - table || sz > rsrcLen - table - off)
                    {
                        return kFsErrCorrupt;
                    }
                    const std::uint8_t *block = rsrc + table + off;
                    const std::uint32_t chunkWant =
                        ((want - produced) > kDecmpfsChunkSize) ? kDecmpfsChunkSize
                                                                : (want - produced);

                    if (sz > 0 && block[0] == kDecmpfsStoredMarker)
                    {
                        if (sz - 1u < chunkWant)
                        {
                            return kFsErrCorrupt;
                        }
                        std::memcpy(out + produced, block + 1, chunkWant);
                    }
                    else
                    {
                        const std::int32_t ir =
                            inflateZlib(block, sz, out + produced, chunkWant, chunkWant);
                        if (ir < 0)
                        {
                            return ir;
                        }
                    }
                    produced += chunkWant;
                }
                if (produced != want)
                {
                    return kFsErrCorrupt;
                }
                return static_cast<std::int32_t>(want);
            }

            std::int32_t decodeChunkedResource(std::uint32_t compressionType,
                                               const std::uint8_t *rsrc, std::uint32_t rsrcLen,
                                               std::uint32_t want, std::uint8_t *out)
            {
                if (rsrcLen < 8)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t headerSize = loadLe32(rsrc);
                if (headerSize < 8 || headerSize > rsrcLen || (headerSize % 4u) != 0)
                {
                    return kFsErrCorrupt;
                }
                const std::uint32_t nSlots = (headerSize / 4u) - 1u;
                std::uint32_t produced = 0;
                std::uint32_t src = headerSize;
                for (std::uint32_t i = 0; i < nSlots; ++i)
                {
                    if (produced >= want)
                    {
                        break;
                    }
                    const std::uint32_t end = loadLe32(rsrc + 4u + i * 4u);
                    if (end < src || end > rsrcLen)
                    {
                        return kFsErrCorrupt;
                    }
                    const std::uint8_t *chunk = rsrc + src;
                    const std::uint32_t chunkLen = end - src;
                    const std::uint32_t chunkWant =
                        ((want - produced) > kDecmpfsChunkSize) ? kDecmpfsChunkSize
                                                                : (want - produced);

                    std::int32_t ir = kFsErrInvalid;
                    if (compressionType == kDecmpfsTypeLzvnResource)
                    {
                        ir = inflateLzvn(chunk, chunkLen, out + produced, chunkWant);
                    }
                    else if (compressionType == kDecmpfsTypeLzfseResource)
                    {
                        ir = inflateLzfse(chunk, chunkLen, out + produced, chunkWant, chunkWant);
                    }
                    else
                    {
                        return kFsErrInvalid;
                    }
                    if (ir < 0)
                    {
                        return ir;
                    }
                    produced += chunkWant;
                    src = end;
                }
                if (produced != want)
                {
                    return kFsErrCorrupt;
                }
                return static_cast<std::int32_t>(want);
            }
        }  // namespace

        bool decmpfsTypeIsResource(std::uint32_t compressionType)
        {
            return compressionType == kDecmpfsTypeZlibResource ||
                   compressionType == kDecmpfsTypeLzvnResource ||
                   compressionType == kDecmpfsTypeLzfseResource;
        }

        bool decmpfsTypeIsInline(std::uint32_t compressionType)
        {
            return compressionType == kDecmpfsTypeUncompressedInline ||
                   compressionType == kDecmpfsTypeZlibInline ||
                   compressionType == kDecmpfsTypeLzvnInline ||
                   compressionType == kDecmpfsTypeLzfseInline;
        }

        std::int32_t parseDecmpfsHeader(const std::uint8_t *attr, std::uint32_t attrLen,
                                        DecmpfsHeader &out)
        {
            if (attr == nullptr || attrLen < kDecmpfsHeaderSize)
            {
                return kFsErrCorrupt;
            }

            out.magic = loadLe32(attr);
            out.compressionType = loadLe32(attr + 4);
            out.uncompressedSize = loadLe64(attr + 8);
            if (out.magic != kDecmpfsMagic)
            {
                return kFsErrCorrupt;
            }
            if (out.uncompressedSize > kDecmpfsMaxUncompressed)
            {
                return kFsErrInvalid;
            }
            return kFsOk;
        }

        std::int32_t decompressDecmpfsInline(const std::uint8_t *attr, std::uint32_t attrLen,
                                             std::uint8_t *out, std::uint32_t outMax)
        {
            DecmpfsHeader hdr{};
            const std::int32_t ph = parseDecmpfsHeader(attr, attrLen, hdr);
            if (ph != kFsOk)
            {
                return ph;
            }
            if (!decmpfsTypeIsInline(hdr.compressionType))
            {
                return kFsErrInvalid;
            }
            if (out == nullptr || outMax < hdr.uncompressedSize)
            {
                return kFsErrInvalid;
            }

            const std::uint8_t *payload = attr + kDecmpfsHeaderSize;
            const std::uint32_t payloadLen = attrLen - kDecmpfsHeaderSize;
            const std::uint32_t want = static_cast<std::uint32_t>(hdr.uncompressedSize);

            if (hdr.compressionType == kDecmpfsTypeUncompressedInline)
            {
                if (payloadLen < want)
                {
                    return kFsErrCorrupt;
                }
                if (want > 0)
                {
                    std::memcpy(out, payload, want);
                }
                return static_cast<std::int32_t>(want);
            }

            if (hdr.compressionType == kDecmpfsTypeZlibInline)
            {
                if (payloadLen == 0)
                {
                    return kFsErrCorrupt;
                }
                if (payload[0] == kDecmpfsStoredMarker)
                {
                    if (payloadLen - 1u < want)
                    {
                        return kFsErrCorrupt;
                    }
                    if (want > 0)
                    {
                        std::memcpy(out, payload + 1, want);
                    }
                    return static_cast<std::int32_t>(want);
                }
                return inflateZlib(payload, payloadLen, out, outMax, want);
            }

            if (hdr.compressionType == kDecmpfsTypeLzvnInline)
            {
                if (payloadLen == 0)
                {
                    return kFsErrCorrupt;
                }
                if (payload[0] == kDecmpfsLzvnStoredMarker)
                {
                    if (payloadLen - 1u < want)
                    {
                        return kFsErrCorrupt;
                    }
                    if (want > 0)
                    {
                        std::memcpy(out, payload + 1, want);
                    }
                    return static_cast<std::int32_t>(want);
                }
                return inflateLzvn(payload, payloadLen, out, want);
            }

            if (hdr.compressionType == kDecmpfsTypeLzfseInline)
            {
                if (payloadLen == 0)
                {
                    return kFsErrCorrupt;
                }
                return inflateLzfse(payload, payloadLen, out, outMax, want);
            }

            return kFsErrInvalid;
        }

        std::int32_t decompressDecmpfsResource(std::uint32_t compressionType,
                                               std::uint64_t uncompressedSize,
                                               const std::uint8_t *rsrc, std::uint32_t rsrcLen,
                                               std::uint8_t *out, std::uint32_t outMax)
        {
            if (!decmpfsTypeIsResource(compressionType))
            {
                return kFsErrInvalid;
            }
            if (uncompressedSize > kDecmpfsMaxUncompressed)
            {
                return kFsErrInvalid;
            }
            const std::uint32_t want = static_cast<std::uint32_t>(uncompressedSize);
            if (out == nullptr || outMax < want || rsrc == nullptr)
            {
                return kFsErrInvalid;
            }
            if (compressionType == kDecmpfsTypeZlibResource)
            {
                return decodeZlibResource(rsrc, rsrcLen, want, out);
            }
            return decodeChunkedResource(compressionType, rsrc, rsrcLen, want, out);
        }

        std::int32_t encodeDecmpfsType1(const std::uint8_t *payload, std::uint32_t payloadLen,
                                        std::uint8_t *out, std::uint32_t outMax,
                                        std::uint32_t &outLen)
        {
            outLen = 0;
            if (out == nullptr || (payloadLen > 0 && payload == nullptr) ||
                payloadLen > kDecmpfsMaxUncompressed)
            {
                return kFsErrInvalid;
            }
            const std::uint32_t need = kDecmpfsHeaderSize + payloadLen;
            if (outMax < need)
            {
                return kFsErrInvalid;
            }
            storeLe32(out + 0, kDecmpfsMagic);
            storeLe32(out + 4, kDecmpfsTypeUncompressedInline);
            storeLe64(out + 8, payloadLen);
            if (payloadLen > 0)
            {
                std::memcpy(out + kDecmpfsHeaderSize, payload, payloadLen);
            }
            outLen = need;
            return kFsOk;
        }

        std::int32_t encodeDecmpfsType3Stored(const std::uint8_t *payload, std::uint32_t payloadLen,
                                              std::uint8_t *out, std::uint32_t outMax,
                                              std::uint32_t &outLen)
        {
            outLen = 0;
            if (out == nullptr || (payloadLen > 0 && payload == nullptr) ||
                payloadLen > kDecmpfsMaxUncompressed)
            {
                return kFsErrInvalid;
            }
            const std::uint32_t need = kDecmpfsHeaderSize + 1u + payloadLen;
            if (outMax < need)
            {
                return kFsErrInvalid;
            }
            storeLe32(out + 0, kDecmpfsMagic);
            storeLe32(out + 4, kDecmpfsTypeZlibInline);
            storeLe64(out + 8, payloadLen);
            out[kDecmpfsHeaderSize] = kDecmpfsStoredMarker;
            if (payloadLen > 0)
            {
                std::memcpy(out + kDecmpfsHeaderSize + 1, payload, payloadLen);
            }
            outLen = need;
            return kFsOk;
        }

        std::int32_t encodeDecmpfsResourceHeader(std::uint32_t compressionType,
                                                 std::uint64_t uncompressedSize,
                                                 std::uint8_t *out, std::uint32_t outMax,
                                                 std::uint32_t &outLen)
        {
            outLen = 0;
            if (out == nullptr || outMax < kDecmpfsHeaderSize ||
                !decmpfsTypeIsResource(compressionType) ||
                uncompressedSize > kDecmpfsMaxUncompressed)
            {
                return kFsErrInvalid;
            }
            storeLe32(out + 0, kDecmpfsMagic);
            storeLe32(out + 4, compressionType);
            storeLe64(out + 8, uncompressedSize);
            outLen = kDecmpfsHeaderSize;
            return kFsOk;
        }

    }  // namespace hfsplus
}  // namespace fs
