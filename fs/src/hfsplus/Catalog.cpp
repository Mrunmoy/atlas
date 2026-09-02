#include "fs/hfsplus/Catalog.h"

#include "fs/hfsplus/Endian.h"

#include <cstring>

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            std::uint32_t hfsDateNow()
            {
                return 0xC0000000u;
            }
        }  // namespace

        void Catalog::bind(BTree *tree, bool caseSensitive)
        {
            m_tree = tree;
            m_caseSensitive = caseSensitive;
        }

        std::int32_t Catalog::encodeCatalogKey(std::uint32_t parentCnid,
                                               const std::uint16_t *nameBe, std::uint16_t nameLen,
                                               std::uint8_t *out, std::uint16_t outMax,
                                               std::uint16_t &outLen)
        {
            const std::uint16_t need = static_cast<std::uint16_t>(4 + 2 + nameLen * 2);
            if (out == nullptr || outMax < need)
            {
                return kFsErrInvalid;
            }
            if (nameLen > 0 && nameBe == nullptr)
            {
                return kFsErrInvalid;
            }
            storeBe32(out, parentCnid);
            storeBe16(out + 4, nameLen);
            for (std::uint16_t i = 0; i < nameLen; ++i)
            {
                storeBe16(out + 6 + i * 2, nameBe[i]);
            }
            outLen = need;
            return kFsOk;
        }

        int Catalog::catalogKeyCompare(const std::uint8_t *a, std::uint16_t aLen,
                                       const std::uint8_t *b, std::uint16_t bLen, void *ctx)
        {
            const auto *cctx = static_cast<CatalogCompareCtx *>(ctx);
            if (aLen < 6 || bLen < 6)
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

            const std::uint32_t pa = loadBe32(a);
            const std::uint32_t pb = loadBe32(b);
            if (pa < pb)
            {
                return -1;
            }

            if (pa > pb)
            {
                return 1;
            }

            const std::uint16_t naLen = loadBe16(a + 4);
            const std::uint16_t nbLen = loadBe16(b + 4);
            const std::uint16_t *na = reinterpret_cast<const std::uint16_t *>(a + 6);
            const std::uint16_t *nb = reinterpret_cast<const std::uint16_t *>(b + 6);
            return UnicodeConverter::compareUtf16Be(na, naLen, nb, nbLen,
                                                    cctx != nullptr && cctx->caseSensitive);
        }

        std::int32_t Catalog::lookupUtf16(std::uint32_t parentCnid, const std::uint16_t *nameBe,
                                          std::uint16_t nameLen, CatalogLookupResult &out)
        {
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeCatalogKey(parentCnid, nameBe, nameLen, m_keyScratch.data(),
                                 static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            CatalogCompareCtx ctx{m_caseSensitive};
            std::uint32_t nodeNum = 0;
            std::uint16_t recIdx = 0;
            bool found = false;
            const std::int32_t sr = m_tree->search(m_keyScratch.data(), keyLen, catalogKeyCompare,
                                                   &ctx, nodeNum, recIdx, found);
            if (sr != kFsOk)
            {
                return sr;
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
            const std::uint8_t *data = m_tree->recordData(recIdx, dataLen);
            if (dataLen > sizeof(out.recordBuf))
            {
                return kFsErrCorrupt;
            }
            std::memcpy(out.recordBuf, data, dataLen);
            out.recordLen = dataLen;
            out.recordType = loadBe16(data);

            if (out.recordType == kCatalogFolderRecord)
            {
                CatalogFolderRecord fr{};
                const std::int32_t dr = decodeFolderRecord(data, dataLen, fr);
                if (dr != kFsOk)
                {
                    return dr;
                }

                out.cnid = fr.folderId;
            }
            else if (out.recordType == kCatalogFileRecord)
            {
                CatalogFileRecord fr{};
                const std::int32_t dr = decodeFileRecord(data, dataLen, fr);
                if (dr != kFsOk)
                {
                    return dr;
                }

                out.cnid = fr.fileId;
            }
            else if (out.recordType == kCatalogThreadRecord)
            {
                CatalogThreadRecord tr{};
                const std::int32_t dr = decodeThreadRecord(data, dataLen, tr);
                if (dr != kFsOk)
                {
                    return dr;
                }

                out.cnid = parentCnid;
            }
            else
            {
                return kFsErrCorrupt;
            }
            return kFsOk;
        }

        std::int32_t Catalog::lookup(std::uint32_t parentCnid, const char *utf8Name,
                                     CatalogLookupResult &out)
        {
            if (utf8Name == nullptr)
            {
                return kFsErrInvalid;
            }
            const std::uint16_t n = UnicodeConverter::utf8ToUtf16Be(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }
            return lookupUtf16(parentCnid, m_nameScratch.data(), n, out);
        }

        std::int32_t Catalog::walkPath(const char *utf8Path, std::uint32_t &outCnid, bool wantDir)
        {
            if (utf8Path == nullptr || utf8Path[0] != '/')
            {
                return kFsErrInvalid;
            }

            if (utf8Path[1] == '\0')
            {
                outCnid = kCnRootFolder;
                return kFsOk;
            }

            std::uint32_t cnid = kCnRootFolder;
            const char *p = utf8Path + 1;

            while (*p != '\0')
            {
                const char *start = p;
                while (*p != '\0' && *p != '/')
                {
                    ++p;
                }

                const std::uint32_t segLen = static_cast<std::uint32_t>(p - start);
                if (segLen == 0 || segLen >= kMaxPathLen)
                {
                    return kFsErrInvalid;
                }

                char seg[kMaxPathLen]{};
                std::memcpy(seg, start, segLen);
                seg[segLen] = '\0';

                CatalogLookupResult lr{};
                const std::int32_t lk = lookup(cnid, seg, lr);
                if (lk != kFsOk)
                {
                    return lk;
                }

                if (*p == '/')
                {
                    if (lr.recordType != kCatalogFolderRecord)
                    {
                        return kFsErrNotFound;
                    }
                    ++p;
                }
                else if (wantDir && lr.recordType != kCatalogFolderRecord)
                {
                    return kFsErrNotFound;
                }

                cnid = lr.cnid;
            }

            outCnid = cnid;
            return kFsOk;
        }

        std::int32_t Catalog::resolvePath(const char *utf8Path, std::uint32_t &outCnid)
        {
            return walkPath(utf8Path, outCnid, false);
        }

        std::int32_t Catalog::statPath(const char *utf8Path, FileStat &out, std::uint32_t &outCnid)
        {
            const std::int32_t rc = resolvePath(utf8Path, outCnid);
            if (rc != kFsOk)
            {
                return rc;
            }

            if (utf8Path[0] == '/' && utf8Path[1] == '\0')
            {
                out.size = 0;
                out.attributes = kAttrDirectory;
                return kFsOk;
            }

            const char *lastSlash = utf8Path;
            for (const char *c = utf8Path; *c != '\0'; ++c)
            {
                if (*c == '/')
                {
                    lastSlash = c;
                }
            }
            const char *name = (lastSlash == utf8Path) ? lastSlash + 1 : lastSlash + 1;
            std::uint32_t parent = kCnRootFolder;
            if (lastSlash != utf8Path)
            {
                char parentPath[kMaxPathLen]{};
                const std::uint32_t plen = static_cast<std::uint32_t>(lastSlash - utf8Path);
                if (plen >= kMaxPathLen)
                {
                    return kFsErrInvalid;
                }
                std::memcpy(parentPath, utf8Path, plen);
                parentPath[plen] = '\0';
                const std::int32_t pr = resolvePath(parentPath, parent);
                if (pr != kFsOk)
                {
                    return pr;
                }
            }

            CatalogLookupResult lr{};
            const std::int32_t lk = lookup(parent, name, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (lr.recordType == kCatalogFolderRecord)
            {
                out.size = 0;
                out.attributes = kAttrDirectory;
            }
            else if (lr.recordType == kCatalogFileRecord)
            {
                CatalogFileRecord fr{};
                decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
                out.size = static_cast<std::uint32_t>(fr.dataFork.logicalSize);
                out.attributes = kAttrArchive;
            }
            else
            {
                return kFsErrNotFound;
            }
            return kFsOk;
        }

        std::int32_t Catalog::decodeFolderRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                 CatalogFolderRecord &out)
        {
            if (data == nullptr || dataLen < 32)
            {
                return kFsErrCorrupt;
            }
            out.recordType = static_cast<std::int16_t>(loadBe16(data + 0));
            out.flags = loadBe16(data + 2);
            out.valence = loadBe32(data + 4);
            out.folderId = loadBe32(data + 8);
            out.createDate = loadBe32(data + 12);
            out.contentModDate = loadBe32(data + 16);
            out.attributeModDate = loadBe32(data + 20);
            out.accessDate = loadBe32(data + 24);
            out.backupDate = loadBe32(data + 28);
            return kFsOk;
        }

        std::int32_t Catalog::encodeFolderRecord(const CatalogFolderRecord &rec, std::uint8_t *out,
                                                 std::uint16_t outMax, std::uint16_t &outLen)
        {
            if (out == nullptr || outMax < 32)
            {
                return kFsErrInvalid;
            }
            storeBe16(out + 0, static_cast<std::uint16_t>(rec.recordType));
            storeBe16(out + 2, rec.flags);
            storeBe32(out + 4, rec.valence);
            storeBe32(out + 8, rec.folderId);
            storeBe32(out + 12, rec.createDate);
            storeBe32(out + 16, rec.contentModDate);
            storeBe32(out + 20, rec.attributeModDate);
            storeBe32(out + 24, rec.accessDate);
            storeBe32(out + 28, rec.backupDate);
            outLen = 32;
            return kFsOk;
        }

        std::int32_t Catalog::decodeFileRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                               CatalogFileRecord &out)
        {
            if (data == nullptr || dataLen < 112)
            {
                return kFsErrCorrupt;
            }
            out.recordType = static_cast<std::int16_t>(loadBe16(data + 0));
            out.flags = loadBe16(data + 2);
            out.fileId = loadBe32(data + 8);
            out.createDate = loadBe32(data + 12);
            out.contentModDate = loadBe32(data + 16);
            out.attributeModDate = loadBe32(data + 20);
            out.accessDate = loadBe32(data + 24);
            out.backupDate = loadBe32(data + 28);
            readForkData(data + 32, out.dataFork);
            return kFsOk;
        }

        std::int32_t Catalog::encodeFileRecord(const CatalogFileRecord &rec, std::uint8_t *out,
                                               std::uint16_t outMax, std::uint16_t &outLen)
        {
            if (out == nullptr || outMax < 112)
            {
                return kFsErrInvalid;
            }
            storeBe16(out + 0, static_cast<std::uint16_t>(rec.recordType));
            storeBe16(out + 2, rec.flags);
            storeBe32(out + 4, 0);
            storeBe32(out + 8, rec.fileId);
            storeBe32(out + 12, rec.createDate);
            storeBe32(out + 16, rec.contentModDate);
            storeBe32(out + 20, rec.attributeModDate);
            storeBe32(out + 24, rec.accessDate);
            storeBe32(out + 28, rec.backupDate);
            writeForkData(out + 32, rec.dataFork);
            std::memset(out + 112, 0, outMax - 112);
            outLen = 112;
            return kFsOk;
        }

        std::int32_t Catalog::decodeThreadRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                 CatalogThreadRecord &out)
        {
            if (data == nullptr || dataLen < 12)
            {
                return kFsErrCorrupt;
            }
            out.recordType = static_cast<std::int16_t>(loadBe16(data + 0));
            out.reserved = loadBe32(data + 2);
            out.parentId = loadBe32(data + 6);
            out.nameLen = loadBe16(data + 10);
            for (std::uint16_t i = 0; i < out.nameLen && i < kMaxUtf16Name; ++i)
            {
                out.nameBe[i] = loadBe16(data + 12 + i * 2);
            }
            return kFsOk;
        }

        std::int32_t Catalog::encodeThreadRecord(const CatalogThreadRecord &rec, std::uint8_t *out,
                                                 std::uint16_t outMax, std::uint16_t &outLen)
        {
            const std::uint16_t need = static_cast<std::uint16_t>(12 + rec.nameLen * 2);
            if (out == nullptr || outMax < need)
            {
                return kFsErrInvalid;
            }
            storeBe16(out + 0, static_cast<std::uint16_t>(rec.recordType));
            storeBe32(out + 2, rec.reserved);
            storeBe32(out + 6, rec.parentId);
            storeBe16(out + 10, rec.nameLen);
            for (std::uint16_t i = 0; i < rec.nameLen; ++i)
            {
                storeBe16(out + 12 + i * 2, rec.nameBe[i]);
            }
            outLen = need;
            return kFsOk;
        }

        std::int32_t Catalog::createFile(std::uint32_t parentCnid, const char *utf8Name,
                                         std::uint32_t fileId, const ForkData &dataFork)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToUtf16Be(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }

            CatalogLookupResult existing{};
            if (lookupUtf16(parentCnid, m_nameScratch.data(), n, existing) == kFsOk)
            {
                return kFsErrExists;
            }

            std::uint16_t keyLen = 0;
            encodeCatalogKey(parentCnid, m_nameScratch.data(), n, m_keyScratch.data(),
                             static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);

            CatalogFileRecord fr{};
            fr.fileId = fileId;
            fr.createDate = hfsDateNow();
            fr.contentModDate = fr.createDate;
            fr.dataFork = dataFork;

            std::uint16_t recLen = 0;
            encodeFileRecord(fr, m_recScratch.data(),
                             static_cast<std::uint16_t>(m_recScratch.size()), recLen);

            CatalogCompareCtx ctx{m_caseSensitive};
            const std::int32_t ir = m_tree->insert(m_keyScratch.data(), keyLen, m_recScratch.data(),
                                                   recLen, catalogKeyCompare, &ctx);
            if (ir != kFsOk)
            {
                return ir;
            }

            CatalogThreadRecord tr{};
            tr.parentId = parentCnid;
            tr.nameLen = n;
            for (std::uint16_t i = 0; i < n; ++i)
            {
                tr.nameBe[i] = m_nameScratch[i];
            }
            std::uint16_t tLen = 0;
            encodeThreadRecord(tr, m_recScratch.data(),
                               static_cast<std::uint16_t>(m_recScratch.size()), tLen);

            // HFS+ thread key is (cnid, empty name) — never (cnid, file name).
            std::uint16_t threadKeyLen = 0;
            encodeCatalogKey(fileId, nullptr, 0, m_keyScratch.data(),
                             static_cast<std::uint16_t>(m_keyScratch.size()), threadKeyLen);

            return m_tree->insert(m_keyScratch.data(), threadKeyLen, m_recScratch.data(), tLen,
                                  catalogKeyCompare, &ctx);
        }

        std::int32_t Catalog::updateFileFork(std::uint32_t parentCnid, const char *utf8Name,
                                             const ForkData &dataFork)
        {
            CatalogLookupResult lr{};
            const std::int32_t lk = lookup(parentCnid, utf8Name, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (lr.recordType != kCatalogFileRecord)
            {
                return kFsErrIsDir;
            }

            CatalogFileRecord fr{};
            const std::int32_t dr = decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
            if (dr != kFsOk)
            {
                return dr;
            }

            fr.dataFork = dataFork;
            fr.contentModDate = hfsDateNow();

            const std::uint16_t n = UnicodeConverter::utf8ToUtf16Be(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeCatalogKey(parentCnid, m_nameScratch.data(), n, m_keyScratch.data(),
                                 static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            CatalogCompareCtx ctx{m_caseSensitive};
            std::uint16_t recLen = 0;
            const std::int32_t er = encodeFileRecord(
                fr, m_recScratch.data(), static_cast<std::uint16_t>(m_recScratch.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return m_tree->replaceRecordData(m_keyScratch.data(), keyLen, m_recScratch.data(),
                                             recLen, catalogKeyCompare, &ctx);
        }

        std::int32_t Catalog::mkdir(std::uint32_t parentCnid, const char *utf8Name,
                                    std::uint32_t folderId)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToUtf16Be(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }

            CatalogLookupResult existing{};
            if (lookupUtf16(parentCnid, m_nameScratch.data(), n, existing) == kFsOk)
            {
                return kFsErrExists;
            }

            std::uint16_t keyLen = 0;
            encodeCatalogKey(parentCnid, m_nameScratch.data(), n, m_keyScratch.data(),
                             static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);

            CatalogFolderRecord fr{};
            fr.folderId = folderId;
            fr.valence = 0;
            fr.createDate = hfsDateNow();
            fr.contentModDate = fr.createDate;

            std::uint16_t recLen = 0;
            encodeFolderRecord(fr, m_recScratch.data(),
                               static_cast<std::uint16_t>(m_recScratch.size()), recLen);

            CatalogCompareCtx ctx{m_caseSensitive};
            const std::int32_t ir = m_tree->insert(m_keyScratch.data(), keyLen, m_recScratch.data(),
                                                   recLen, catalogKeyCompare, &ctx);
            if (ir != kFsOk)
            {
                return ir;
            }

            CatalogThreadRecord tr{};
            tr.parentId = parentCnid;
            tr.nameLen = n;
            for (std::uint16_t i = 0; i < n; ++i)
            {
                tr.nameBe[i] = m_nameScratch[i];
            }
            std::uint16_t tLen = 0;
            encodeThreadRecord(tr, m_recScratch.data(),
                               static_cast<std::uint16_t>(m_recScratch.size()), tLen);

            // HFS+ thread key is (cnid, empty name).
            std::uint16_t threadKeyLen = 0;
            encodeCatalogKey(folderId, nullptr, 0, m_keyScratch.data(),
                             static_cast<std::uint16_t>(m_keyScratch.size()), threadKeyLen);

            return m_tree->insert(m_keyScratch.data(), threadKeyLen, m_recScratch.data(), tLen,
                                  catalogKeyCompare, &ctx);
        }

        std::int32_t Catalog::remove(std::uint32_t parentCnid, const char *utf8Name,
                                     CatalogLookupResult *out)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToUtf16Be(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }

            CatalogLookupResult lr{};
            const std::int32_t lk = lookupUtf16(parentCnid, m_nameScratch.data(), n, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (out != nullptr)
            {
                *out = lr;
            }

            const std::uint32_t cnid = lr.cnid;
            CatalogCompareCtx ctx{m_caseSensitive};

            std::uint16_t keyLen = 0;
            encodeCatalogKey(parentCnid, m_nameScratch.data(), n, m_keyScratch.data(),
                             static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);

            const std::int32_t rr =
                m_tree->remove(m_keyScratch.data(), keyLen, catalogKeyCompare, &ctx);
            if (rr != kFsOk)
            {
                return rr;
            }

            if (lr.recordType == kCatalogFolderRecord || lr.recordType == kCatalogFileRecord)
            {
                encodeCatalogKey(cnid, nullptr, 0, m_keyScratch.data(),
                                 static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
                const std::int32_t tr =
                    m_tree->remove(m_keyScratch.data(), keyLen, catalogKeyCompare, &ctx);
                if (tr != kFsOk)
                {
                    return tr;
                }
            }

            return kFsOk;
        }

        std::int32_t Catalog::rename(std::uint32_t parentCnid, const char *utf8Name,
                                     std::uint32_t newParentCnid, const char *newUtf8Name)
        {
            CatalogLookupResult lr{};
            const std::int32_t lk = lookup(parentCnid, utf8Name, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (lr.recordType == kCatalogFileRecord)
            {
                CatalogFileRecord fr{};
                decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
                const std::int32_t rm = remove(parentCnid, utf8Name);
                if (rm != kFsOk)
                {
                    return rm;
                }
                return createFile(newParentCnid, newUtf8Name, fr.fileId, fr.dataFork);
            }

            if (lr.recordType == kCatalogFolderRecord)
            {
                CatalogFolderRecord fr{};
                decodeFolderRecord(lr.recordBuf, lr.recordLen, fr);
                const std::int32_t rm = remove(parentCnid, utf8Name);
                if (rm != kFsOk)
                {
                    return rm;
                }
                return mkdir(newParentCnid, newUtf8Name, fr.folderId);
            }

            return kFsErrInvalid;
        }

    }  // namespace hfsplus
}  // namespace fs
