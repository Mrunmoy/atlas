#include "fs/hfsplus/Attributes.h"

#include "fs/hfsplus/Endian.h"

#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        void Attributes::bind(BTree *tree)
        {
            m_tree = tree;
        }

        std::int32_t Attributes::encodeAttrKey(std::uint32_t fileId, std::uint32_t startBlock,
                                               const std::uint16_t *nameBe, std::uint16_t nameLen,
                                               std::uint8_t *out, std::uint16_t outMax,
                                               std::uint16_t &outLen)
        {
            const std::uint16_t need =
                static_cast<std::uint16_t>(kAttrKeyMinLength + nameLen * 2u);
            if (out == nullptr || outMax < need || nameLen > kMaxAttrNameLen)
            {
                return kFsErrInvalid;
            }
            if (nameLen > 0 && nameBe == nullptr)
            {
                return kFsErrInvalid;
            }

            storeBe16(out + 0, 0);  // pad
            storeBe32(out + 2, fileId);
            storeBe32(out + 6, startBlock);
            storeBe16(out + 10, nameLen);
            for (std::uint16_t i = 0; i < nameLen; ++i)
            {
                storeBe16(out + 12 + i * 2, nameBe[i]);
            }
            outLen = need;
            return kFsOk;
        }

        int Attributes::attrKeyCompare(const std::uint8_t *a, std::uint16_t aLen,
                                       const std::uint8_t *b, std::uint16_t bLen, void * /*ctx*/)
        {
            if (a == nullptr || b == nullptr || aLen < kAttrKeyMinLength ||
                bLen < kAttrKeyMinLength)
            {
                if (aLen < bLen)
                {
                    return -1;
                }
                if (aLen > bLen)
                {
                    return 1;
                }
                return 0;
            }

            const std::uint32_t aId = loadBe32(a + 2);
            const std::uint32_t bId = loadBe32(b + 2);
            if (aId != bId)
            {
                return (aId < bId) ? -1 : 1;
            }

            const std::uint16_t aNameLen = loadBe16(a + 10);
            const std::uint16_t bNameLen = loadBe16(b + 10);
            if (aLen < kAttrKeyMinLength + aNameLen * 2u ||
                bLen < kAttrKeyMinLength + bNameLen * 2u)
            {
                if (aLen < bLen)
                {
                    return -1;
                }
                if (aLen > bLen)
                {
                    return 1;
                }
                return 0;
            }

            // Attribute names: binary UTF-16 compare (Darwin AttrKeyCompare).
            const std::uint16_t n = (aNameLen < bNameLen) ? aNameLen : bNameLen;
            for (std::uint16_t i = 0; i < n; ++i)
            {
                const std::uint16_t ca = loadBe16(a + 12 + static_cast<std::uint32_t>(i) * 2u);
                const std::uint16_t cb = loadBe16(b + 12 + static_cast<std::uint32_t>(i) * 2u);
                if (ca != cb)
                {
                    return (ca < cb) ? -1 : 1;
                }
            }
            if (aNameLen != bNameLen)
            {
                return (aNameLen < bNameLen) ? -1 : 1;
            }

            const std::uint32_t aStart = loadBe32(a + 6);
            const std::uint32_t bStart = loadBe32(b + 6);
            if (aStart != bStart)
            {
                return (aStart < bStart) ? -1 : 1;
            }
            return 0;
        }

        std::int32_t Attributes::encodeInlineRecord(const std::uint8_t *data, std::uint32_t dataLen,
                                                    std::uint8_t *out, std::uint16_t outMax,
                                                    std::uint16_t &outLen)
        {
            if (out == nullptr || dataLen > kAttrInlineMaxSize ||
                outMax < kAttrInlineHeaderSize + dataLen || (dataLen > 0 && data == nullptr))
            {
                return kFsErrInvalid;
            }

            storeBe32(out + 0, kAttrRecInlineData);
            storeBe32(out + 4, 0);
            storeBe32(out + 8, 0);
            storeBe32(out + 12, dataLen);
            if (dataLen > 0)
            {
                std::memcpy(out + kAttrInlineHeaderSize, data, dataLen);
            }
            outLen = static_cast<std::uint16_t>(kAttrInlineHeaderSize + dataLen);
            return kFsOk;
        }

        std::int32_t Attributes::decodeInlineRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                    const std::uint8_t *&outData,
                                                    std::uint32_t &outSize)
        {
            outData = nullptr;
            outSize = 0;
            if (data == nullptr || dataLen < kAttrInlineHeaderSize)
            {
                return kFsErrCorrupt;
            }
            if (loadBe32(data) != kAttrRecInlineData)
            {
                return kFsErrInvalid;
            }
            outSize = loadBe32(data + 12);
            // Computed as (dataLen - header) vs outSize, not (header + outSize) vs
            // dataLen -- outSize is an untrusted 32-bit on-disk field and
            // `kAttrInlineHeaderSize + outSize` can wrap past UINT32_MAX for a
            // corrupted value near it, letting a bogus outSize slip through as
            // "valid" once dataLen (a uint16_t, always small) compares greater
            // than the wrapped result.
            if (outSize > static_cast<std::uint32_t>(dataLen) - kAttrInlineHeaderSize)
            {
                return kFsErrCorrupt;
            }
            outData = data + kAttrInlineHeaderSize;
            return kFsOk;
        }

        std::int32_t Attributes::encodeForkDataRecord(const ForkData &fork, std::uint8_t *out,
                                                      std::uint16_t outMax, std::uint16_t &outLen)
        {
            if (out == nullptr || outMax < kAttrForkDataRecordSize)
            {
                return kFsErrInvalid;
            }
            storeBe32(out + 0, kAttrRecForkData);
            storeBe32(out + 4, 0);
            writeForkData(out + 8, fork);
            outLen = kAttrForkDataRecordSize;
            return kFsOk;
        }

        std::int32_t Attributes::decodeForkDataRecord(const std::uint8_t *data,
                                                      std::uint16_t dataLen, ForkData &out)
        {
            out = {};
            if (data == nullptr || dataLen < kAttrForkDataRecordSize)
            {
                return kFsErrCorrupt;
            }
            if (loadBe32(data) != kAttrRecForkData)
            {
                return kFsErrInvalid;
            }
            readForkData(data + 8, out);
            return kFsOk;
        }

        std::int32_t Attributes::encodeAttrExtentsRecord(const std::array<Extent, 8> &extents,
                                                         std::uint8_t *out, std::uint16_t outMax,
                                                         std::uint16_t &outLen)
        {
            if (out == nullptr || outMax < kAttrExtentsRecordSize)
            {
                return kFsErrInvalid;
            }
            storeBe32(out + 0, kAttrRecExtents);
            storeBe32(out + 4, 0);
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                writeExtent(out + 8 + i * 8, extents[i]);
            }
            outLen = kAttrExtentsRecordSize;
            return kFsOk;
        }

        std::int32_t Attributes::decodeAttrExtentsRecord(const std::uint8_t *data,
                                                         std::uint16_t dataLen,
                                                         std::array<Extent, 8> &out)
        {
            out = {};
            if (data == nullptr || dataLen < kAttrExtentsRecordSize)
            {
                return kFsErrCorrupt;
            }
            if (loadBe32(data) != kAttrRecExtents)
            {
                return kFsErrInvalid;
            }
            for (std::uint32_t i = 0; i < 8; ++i)
            {
                readExtent(data + 8 + i * 8, out[i]);
            }
            return kFsOk;
        }

        std::int32_t Attributes::nameToUtf16(const char *utf8Name, std::uint16_t &outLen)
        {
            if (utf8Name == nullptr || utf8Name[0] == '\0')
            {
                return kFsErrInvalid;
            }
            outLen = UnicodeConverter::utf8ToHfsPlusUtf16(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (outLen == 0 || outLen > kMaxAttrNameLen)
            {
                return kFsErrInvalid;
            }
            return kFsOk;
        }

        std::int32_t Attributes::lookup(std::uint32_t fileId, const std::uint16_t *nameBe,
                                        std::uint16_t nameLen, std::uint32_t &nodeNum,
                                        std::uint16_t &recIndex, bool &found)
        {
            found = false;
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeAttrKey(fileId, 0, nameBe, nameLen, m_keyScratch.data(),
                              static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            return m_tree->search(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr, nodeNum,
                                  recIndex, found);
        }

        std::int32_t Attributes::get(std::uint32_t fileId, const char *utf8Name, std::uint8_t *buf,
                                     std::uint32_t bufSize)
        {
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t lk = lookup(fileId, m_nameScratch.data(), nameLen, nodeNum, recIndex,
                                           found);
            if (lk != kFsOk)
            {
                return lk;
            }
            if (!found)
            {
                return kFsErrNotFound;
            }

            const std::int32_t rn = m_tree->readNode(nodeNum);
            if (rn != kFsOk)
            {
                return rn;
            }

            std::uint16_t dataLen = 0;
            const std::uint8_t *data = m_tree->recordData(recIndex, dataLen);
            if (data == nullptr || dataLen < 4)
            {
                return kFsErrCorrupt;
            }

            const std::uint32_t recType = loadBe32(data);
            if (recType == kAttrRecInlineData)
            {
                const std::uint8_t *payload = nullptr;
                std::uint32_t payloadSize = 0;
                const std::int32_t dr = decodeInlineRecord(data, dataLen, payload, payloadSize);
                if (dr != kFsOk)
                {
                    return dr;
                }
                if (bufSize == 0 || buf == nullptr)
                {
                    return static_cast<std::int32_t>(payloadSize);
                }
                if (bufSize < payloadSize)
                {
                    return kFsErrNoSpace;
                }
                if (payloadSize > 0)
                {
                    std::memcpy(buf, payload, payloadSize);
                }
                return static_cast<std::int32_t>(payloadSize);
            }

            if (recType == kAttrRecForkData)
            {
                ForkData fork{};
                const std::int32_t dr = decodeForkDataRecord(data, dataLen, fork);
                if (dr != kFsOk)
                {
                    return dr;
                }
                if (bufSize == 0 || buf == nullptr)
                {
                    return static_cast<std::int32_t>(fork.logicalSize);
                }
                // Payload lives in the attr fork; volume layer streams via BlockIo.
                return kFsErrInvalid;
            }

            if (recType == kAttrRecExtents)
            {
                return kFsErrInvalid;
            }
            return kFsErrCorrupt;
        }

        std::int32_t Attributes::replaceRecord(std::uint32_t fileId, const std::uint16_t *nameBe,
                                               std::uint16_t nameLen, const std::uint8_t *rec,
                                               std::uint16_t recLen)
        {
            if (m_tree == nullptr || rec == nullptr || recLen == 0)
            {
                return kFsErrInvalid;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeAttrKey(fileId, 0, nameBe, nameLen, m_keyScratch.data(),
                              static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t lk = lookup(fileId, nameBe, nameLen, nodeNum, recIndex, found);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (found)
            {
                const std::int32_t rm =
                    m_tree->remove(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr);
                if (rm != kFsOk)
                {
                    return rm;
                }
            }

            return m_tree->insert(m_keyScratch.data(), keyLen, rec, recLen, attrKeyCompare, nullptr);
        }

        std::int32_t Attributes::set(std::uint32_t fileId, const char *utf8Name,
                                     const std::uint8_t *data, std::uint32_t dataLen)
        {
            if (m_tree == nullptr || (dataLen > 0 && data == nullptr))
            {
                return kFsErrInvalid;
            }
            if (dataLen > kAttrInlineMaxSize)
            {
                return kFsErrNoSpace;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            std::uint16_t recLen = 0;
            const std::int32_t er =
                encodeInlineRecord(data, dataLen, m_recScratch.data(),
                                   static_cast<std::uint16_t>(m_recScratch.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return replaceRecord(fileId, m_nameScratch.data(), nameLen, m_recScratch.data(), recLen);
        }

        std::int32_t Attributes::setForkData(std::uint32_t fileId, const char *utf8Name,
                                             const ForkData &fork)
        {
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            std::uint16_t recLen = 0;
            const std::int32_t er =
                encodeForkDataRecord(fork, m_recScratch.data(),
                                     static_cast<std::uint16_t>(m_recScratch.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return replaceRecord(fileId, m_nameScratch.data(), nameLen, m_recScratch.data(), recLen);
        }

        std::int32_t Attributes::setAttrExtents(std::uint32_t fileId, const char *utf8Name,
                                                std::uint32_t startBlock,
                                                const std::array<Extent, 8> &extents)
        {
            if (m_tree == nullptr || startBlock == 0)
            {
                return kFsErrInvalid;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeAttrKey(fileId, startBlock, m_nameScratch.data(), nameLen, m_keyScratch.data(),
                              static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            std::uint16_t recLen = 0;
            const std::int32_t er =
                encodeAttrExtentsRecord(extents, m_recScratch.data(),
                                        static_cast<std::uint16_t>(m_recScratch.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t sr =
                m_tree->search(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr, nodeNum,
                               recIndex, found);
            if (sr != kFsOk)
            {
                return sr;
            }
            if (found)
            {
                const std::int32_t rm =
                    m_tree->remove(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr);
                if (rm != kFsOk)
                {
                    return rm;
                }
            }
            return m_tree->insert(m_keyScratch.data(), keyLen, m_recScratch.data(), recLen,
                                  attrKeyCompare, nullptr);
        }

        std::int32_t Attributes::lookupAttrExtents(std::uint32_t fileId, const char *utf8Name,
                                                   std::uint32_t startBlock,
                                                   std::array<Extent, 8> &extents, bool &found)
        {
            found = false;
            extents = {};
            if (m_tree == nullptr || startBlock == 0)
            {
                return kFsErrInvalid;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeAttrKey(fileId, startBlock, m_nameScratch.data(), nameLen, m_keyScratch.data(),
                              static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            const std::int32_t sr =
                m_tree->search(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr, nodeNum,
                               recIndex, found);
            if (sr != kFsOk)
            {
                return sr;
            }
            if (!found)
            {
                return kFsOk;
            }

            const std::int32_t rn = m_tree->readNode(nodeNum);
            if (rn != kFsOk)
            {
                return rn;
            }
            std::uint16_t dataLen = 0;
            const std::uint8_t *data = m_tree->recordData(recIndex, dataLen);
            return decodeAttrExtentsRecord(data, dataLen, extents);
        }

        std::int32_t Attributes::removeAttrExtents(std::uint32_t fileId, const char *utf8Name)
        {
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            // Find and delete one matching AttrExtents overflow record per
            // round, via a fresh search from the start of this fileId's
            // records each time, instead of snapshotting all matches into a
            // fixed-size array before deleting any of them: a foreign xattr
            // (not bound by ms-os's own write-time cap) can have arbitrarily
            // many overflow records, and a bounded snapshot silently left
            // records beyond its capacity undeleted. Deleting only after
            // each round's scan is fully done (never interleaving mutation
            // with the walk) keeps node/recordIndex positions valid.
            constexpr std::uint32_t kMaxAttrExtentsRecords = 65536;
            constexpr std::uint32_t kMaxAttrExtentsWalk = 65536;
            for (std::uint32_t round = 0; round < kMaxAttrExtentsRecords; ++round)
            {
                std::uint16_t keyLen = 0;
                const std::int32_t ek =
                    encodeAttrKey(fileId, 0, nullptr, 0, m_keyScratch.data(),
                                  static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
                if (ek != kFsOk)
                {
                    return ek;
                }

                std::uint32_t nodeNum = 0;
                std::uint16_t recIndex = 0;
                bool found = false;
                const std::int32_t sr =
                    m_tree->search(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr, nodeNum,
                                   recIndex, found);
                if (sr != kFsOk)
                {
                    return sr;
                }
                if (m_tree->readNode(nodeNum) != kFsOk)
                {
                    return kFsErrCorrupt;
                }

                std::uint32_t matchStartBlock = 0;
                bool matchFound = false;
                std::uint32_t walked = 0;
                for (;;)
                {
                    if (++walked > kMaxAttrExtentsWalk)
                    {
                        return kFsErrCorrupt;
                    }
                    // A prior round's delete can leave this leaf with fewer
                    // (or zero) records; recordKey() does not bounds-check
                    // recIndex itself, and freed record slots are not
                    // zeroed, so an out-of-range index here would read a
                    // stale leftover "phantom" record instead of stopping.
                    if (recIndex >= m_tree->currentNodeRecordCount())
                    {
                        break;
                    }
                    std::uint16_t kLen = 0;
                    const std::uint8_t *key = m_tree->recordKey(recIndex, kLen);
                    if (key == nullptr || kLen < 12)
                    {
                        break;
                    }
                    const std::uint32_t kid = loadBe32(key + 2);
                    if (kid != fileId)
                    {
                        break;
                    }
                    const std::uint32_t startBlock = loadBe32(key + 6);
                    const std::uint16_t kn = loadBe16(key + 10);
                    if (startBlock != 0 && kn == nameLen &&
                        kLen >= static_cast<std::uint16_t>(12 + kn * 2))
                    {
                        bool nameMatch = true;
                        for (std::uint16_t i = 0; i < nameLen; ++i)
                        {
                            if (loadBe16(key + 12 + i * 2) != m_nameScratch[i])
                            {
                                nameMatch = false;
                                break;
                            }
                        }
                        if (nameMatch)
                        {
                            matchStartBlock = startBlock;
                            matchFound = true;
                            break;
                        }
                    }

                    const std::int32_t nx = m_tree->nextRecord(nodeNum, recIndex);
                    if (nx == kFsErrNotFound)
                    {
                        break;
                    }
                    if (nx != kFsOk)
                    {
                        return nx;
                    }
                }

                if (!matchFound)
                {
                    return kFsOk;
                }

                std::uint16_t delKeyLen = 0;
                const std::int32_t dek =
                    encodeAttrKey(fileId, matchStartBlock, m_nameScratch.data(), nameLen,
                                  m_keyScratch.data(),
                                  static_cast<std::uint16_t>(m_keyScratch.size()), delKeyLen);
                if (dek != kFsOk)
                {
                    return dek;
                }
                const std::int32_t rm =
                    m_tree->remove(m_keyScratch.data(), delKeyLen, attrKeyCompare, nullptr);
                if (rm != kFsOk && rm != kFsErrNotFound)
                {
                    return rm;
                }
            }
            // Absurdly many overflow records for one attribute: treat as
            // corrupt rather than loop forever.
            return kFsErrCorrupt;
        }

        std::int32_t Attributes::inspect(std::uint32_t fileId, const char *utf8Name,
                                         std::uint32_t &recType, ForkData &forkOut)
        {
            recType = 0;
            forkOut = {};
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t lk = lookup(fileId, m_nameScratch.data(), nameLen, nodeNum, recIndex,
                                           found);
            if (lk != kFsOk)
            {
                return lk;
            }
            if (!found)
            {
                return kFsErrNotFound;
            }

            const std::int32_t rn = m_tree->readNode(nodeNum);
            if (rn != kFsOk)
            {
                return rn;
            }

            std::uint16_t dataLen = 0;
            const std::uint8_t *data = m_tree->recordData(recIndex, dataLen);
            if (data == nullptr || dataLen < 4)
            {
                return kFsErrCorrupt;
            }

            recType = loadBe32(data);
            if (recType == kAttrRecInlineData)
            {
                return kFsOk;
            }
            if (recType == kAttrRecForkData)
            {
                return decodeForkDataRecord(data, dataLen, forkOut);
            }
            if (recType == kAttrRecExtents)
            {
                return kFsOk;
            }
            return kFsErrCorrupt;
        }

        std::int32_t Attributes::remove(std::uint32_t fileId, const char *utf8Name)
        {
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t nameLen = 0;
            const std::int32_t nk = nameToUtf16(utf8Name, nameLen);
            if (nk != kFsOk)
            {
                return nk;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeAttrKey(fileId, 0, m_nameScratch.data(), nameLen, m_keyScratch.data(),
                              static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t lk = lookup(fileId, m_nameScratch.data(), nameLen, nodeNum, recIndex,
                                           found);
            if (lk != kFsOk)
            {
                return lk;
            }
            if (!found)
            {
                return kFsErrNotFound;
            }

            return m_tree->remove(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr);
        }

        std::int32_t Attributes::list(std::uint32_t fileId, char *buf, std::uint32_t bufSize)
        {
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            // Position at the first key for this fileId (empty name, startBlock 0).
            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeAttrKey(fileId, 0, nullptr, 0, m_keyScratch.data(),
                              static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t sr =
                m_tree->search(m_keyScratch.data(), keyLen, attrKeyCompare, nullptr, nodeNum,
                               recIndex, found);
            if (sr != kFsOk)
            {
                return sr;
            }

            std::uint32_t needed = 0;
            std::uint32_t written = 0;
            bool scanning = true;

            // Bounds the leaf-chain walk against a corrupted/crafted fLink cycle
            // (BTree::nextRecord has no cycle detection of its own).
            constexpr std::uint32_t kMaxAttrListWalk = 65536;
            std::uint32_t walked = 0;

            while (scanning)
            {
                if (++walked > kMaxAttrListWalk)
                {
                    return kFsErrCorrupt;
                }
                // Empty tree / past end: search leaves nodeNum=0 when root is 0.
                if (nodeNum == 0)
                {
                    break;
                }

                const std::int32_t rn = m_tree->readNode(nodeNum);
                if (rn != kFsOk)
                {
                    return rn;
                }

                // Insertion point may equal numRecords (empty leaf after last remove,
                // or past the last key). Do not read free-space leftovers as a key.
                if (recIndex >= m_tree->currentNodeRecordCount())
                {
                    break;
                }

                std::uint16_t recKeyLen = 0;
                const std::uint8_t *recKey = m_tree->recordKey(recIndex, recKeyLen);
                if (recKey == nullptr || recKeyLen < kAttrKeyMinLength)
                {
                    return kFsErrCorrupt;
                }

                const std::uint32_t recFileId = loadBe32(recKey + 2);
                if (recFileId != fileId)
                {
                    break;
                }

                const std::uint32_t startBlock = loadBe32(recKey + 6);
                const std::uint16_t nameUnits = loadBe16(recKey + 10);
                if (startBlock == 0 && nameUnits > 0)
                {
                    // nameUnits is an on-disk, untrusted field: TN1150 caps attribute
                    // names at kMaxAttrNameLen (127) UTF-16 units, matching the
                    // m_nameScratch/nameBe buffer size below. A larger value is
                    // corruption, not a legitimately longer name -- reject it before
                    // it can be passed unclamped past a fixed-size buffer.
                    if (nameUnits > kMaxAttrNameLen || recKeyLen < kAttrKeyMinLength + nameUnits * 2u)
                    {
                        return kFsErrCorrupt;
                    }

                    char nameUtf8[kMaxPathLen]{};
                    std::array<std::uint16_t, kMaxAttrNameLen> nameBe{};
                    for (std::uint16_t i = 0; i < nameUnits; ++i)
                    {
                        nameBe[i] = loadBe16(recKey + 12 + i * 2);
                    }
                    const std::int32_t u8 =
                        UnicodeConverter::utf16BeToUtf8(nameBe.data(), nameUnits, nameUtf8,
                                                        sizeof(nameUtf8));
                    // A legitimate multi-byte name (e.g. long CJK) that doesn't fit
                    // the fixed nameUtf8 scratch buffer must not fail the whole
                    // listxattr() enumeration -- skip just this one entry so every
                    // other attribute is still listed.
                    if (u8 >= 0)
                    {
                        const std::uint32_t nameBytes =
                            static_cast<std::uint32_t>(u8) + 1u;  // +NUL
                        needed += nameBytes;
                        if (buf != nullptr && bufSize > 0)
                        {
                            if (written + nameBytes > bufSize)
                            {
                                return kFsErrNoSpace;
                            }
                            std::memcpy(buf + written, nameUtf8, static_cast<std::size_t>(u8));
                            buf[written + static_cast<std::uint32_t>(u8)] = '\0';
                            written += nameBytes;
                        }
                    }
                }

                const std::int32_t nr = m_tree->nextRecord(nodeNum, recIndex);
                if (nr == kFsErrNotFound)
                {
                    scanning = false;
                }
                else if (nr != kFsOk)
                {
                    return nr;
                }
            }

            if (bufSize == 0 || buf == nullptr)
            {
                return static_cast<std::int32_t>(needed);
            }
            return static_cast<std::int32_t>(written);
        }

    }  // namespace hfsplus
}  // namespace fs
