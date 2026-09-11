#include "fs/hfsplus/Catalog.h"

#include "fs/hfsplus/Endian.h"
#include "fs/hfsplus/MacTime.h"

#include <cstring>

namespace fs
{
    namespace hfsplus
    {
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
            // nameLen is caller-supplied and, on some paths, ultimately traces back
            // to an on-disk value; reject it before the size math below, which
            // otherwise truncates (4 + 2 + nameLen*2) to uint16_t and can wrap to a
            // tiny "need" that then lets the write loop run far past outMax.
            if (nameLen > kMaxUtf16Name)
            {
                return kFsErrInvalid;
            }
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
            // Keys are big-endian on disk; never reinterpret as host uint16_t*.
            if (aLen < 6u + static_cast<std::uint32_t>(naLen) * 2u ||
                bLen < 6u + static_cast<std::uint32_t>(nbLen) * 2u)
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

            const bool caseSensitive = cctx != nullptr && cctx->caseSensitive;
            if (caseSensitive)
            {
                const std::uint16_t n = (naLen < nbLen) ? naLen : nbLen;
                for (std::uint16_t i = 0; i < n; ++i)
                {
                    const std::uint16_t ca = loadBe16(a + 6 + static_cast<std::uint32_t>(i) * 2u);
                    const std::uint16_t cb = loadBe16(b + 6 + static_cast<std::uint32_t>(i) * 2u);
                    if (ca < cb)
                    {
                        return -1;
                    }
                    if (ca > cb)
                    {
                        return 1;
                    }
                }
                if (naLen < nbLen)
                {
                    return -1;
                }
                if (naLen > nbLen)
                {
                    return 1;
                }
                return 0;
            }

            // HFS+ / case-insensitive HFSX: FastUnicodeCompare (fold + skip ignorables).
            std::uint16_t ia = 0;
            std::uint16_t ib = 0;
            while (true)
            {
                std::uint16_t ca = 0;
                std::uint16_t cb = 0;
                while (ia < naLen && ca == 0)
                {
                    ca = UnicodeConverter::caseFold(
                        loadBe16(a + 6 + static_cast<std::uint32_t>(ia++) * 2u));
                }
                while (ib < nbLen && cb == 0)
                {
                    cb = UnicodeConverter::caseFold(
                        loadBe16(b + 6 + static_cast<std::uint32_t>(ib++) * 2u));
                }
                if (ca != cb)
                {
                    return (ca < cb) ? -1 : 1;
                }
                if (ca == 0)
                {
                    return 0;
                }
            }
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
            // A corrupted node could give a matched record a dataLen of 0 or 1;
            // loadBe16 unconditionally reads 2 bytes and must not do so past
            // the record's own declared extent (which, at nodeSize-1, is also
            // the end of the underlying node buffer itself).
            if (data == nullptr || dataLen < 2 || dataLen > sizeof(out.recordBuf))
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
            else if (isThreadRecord(out.recordType))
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
            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }
            return lookupUtf16(parentCnid, m_nameScratch.data(), n, out);
        }

        std::int32_t Catalog::lookupThread(std::uint32_t cnid, CatalogThreadRecord &out)
        {
            CatalogLookupResult lr{};
            const std::int32_t lk = lookupUtf16(cnid, nullptr, 0, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (!isThreadRecord(lr.recordType))
            {
                return kFsErrCorrupt;
            }
            return decodeThreadRecord(lr.recordBuf, lr.recordLen, out);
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

        std::int32_t Catalog::resolveDirPath(const char *utf8Path, std::uint32_t &outCnid)
        {
            return walkPath(utf8Path, outCnid, true);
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
                out.mode = static_cast<std::uint16_t>(kSIfDir | 0755);
                out.uid = 0;
                out.gid = 0;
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
                CatalogFolderRecord fr{};
                const std::int32_t dr = decodeFolderRecord(lr.recordBuf, lr.recordLen, fr);
                if (dr != kFsOk)
                {
                    return dr;
                }
                out.size = 0;
                out.attributes = kAttrDirectory;
                out.mode = fr.permissions.fileMode;
                out.uid = fr.permissions.ownerId;
                out.gid = fr.permissions.groupId;
            }
            else if (lr.recordType == kCatalogFileRecord)
            {
                CatalogFileRecord fr{};
                const std::int32_t dr = decodeFileRecord(lr.recordBuf, lr.recordLen, fr);
                if (dr != kFsOk)
                {
                    return dr;
                }
                out.size = static_cast<std::uint32_t>(fr.dataFork.logicalSize);
                out.attributes = kAttrArchive;
                out.mode = fr.permissions.fileMode;
                out.uid = fr.permissions.ownerId;
                out.gid = fr.permissions.groupId;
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
            if (data == nullptr || dataLen < kCatalogFolderRecordSize)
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
            readBsdInfo(data + 32, out.permissions);
            std::memcpy(out.userInfo.data(), data + 48, kFinderInfoSize);
            std::memcpy(out.finderInfo.data(), data + 64, kFinderInfoSize);
            out.textEncoding = loadBe32(data + 80);
            out.reserved = loadBe32(data + 84);
            return kFsOk;
        }

        std::int32_t Catalog::encodeFolderRecord(const CatalogFolderRecord &rec, std::uint8_t *out,
                                                 std::uint16_t outMax, std::uint16_t &outLen)
        {
            if (out == nullptr || outMax < kCatalogFolderRecordSize)
            {
                return kFsErrInvalid;
            }
            std::memset(out, 0, kCatalogFolderRecordSize);
            storeBe16(out + 0, static_cast<std::uint16_t>(rec.recordType));
            storeBe16(out + 2, rec.flags);
            storeBe32(out + 4, rec.valence);
            storeBe32(out + 8, rec.folderId);
            storeBe32(out + 12, rec.createDate);
            storeBe32(out + 16, rec.contentModDate);
            storeBe32(out + 20, rec.attributeModDate);
            storeBe32(out + 24, rec.accessDate);
            storeBe32(out + 28, rec.backupDate);
            writeBsdInfo(out + 32, rec.permissions);
            std::memcpy(out + 48, rec.userInfo.data(), kFinderInfoSize);
            std::memcpy(out + 64, rec.finderInfo.data(), kFinderInfoSize);
            storeBe32(out + 80, rec.textEncoding);
            storeBe32(out + 84, rec.reserved);
            outLen = kCatalogFolderRecordSize;
            return kFsOk;
        }

        std::int32_t Catalog::decodeFileRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                               CatalogFileRecord &out)
        {
            if (data == nullptr || dataLen < kCatalogFileRecordSize)
            {
                return kFsErrCorrupt;
            }
            out.recordType = static_cast<std::int16_t>(loadBe16(data + 0));
            out.flags = loadBe16(data + 2);
            out.reserved1 = loadBe32(data + 4);
            out.fileId = loadBe32(data + 8);
            out.createDate = loadBe32(data + 12);
            out.contentModDate = loadBe32(data + 16);
            out.attributeModDate = loadBe32(data + 20);
            out.accessDate = loadBe32(data + 24);
            out.backupDate = loadBe32(data + 28);
            readBsdInfo(data + 32, out.permissions);
            std::memcpy(out.userInfo.data(), data + 48, kFinderInfoSize);
            std::memcpy(out.finderInfo.data(), data + 64, kFinderInfoSize);
            out.textEncoding = loadBe32(data + 80);
            out.reserved2 = loadBe32(data + 84);
            readForkData(data + 88, out.dataFork);
            readForkData(data + 168, out.resourceFork);
            return kFsOk;
        }

        std::int32_t Catalog::encodeFileRecord(const CatalogFileRecord &rec, std::uint8_t *out,
                                               std::uint16_t outMax, std::uint16_t &outLen)
        {
            if (out == nullptr || outMax < kCatalogFileRecordSize)
            {
                return kFsErrInvalid;
            }
            std::memset(out, 0, kCatalogFileRecordSize);
            storeBe16(out + 0, static_cast<std::uint16_t>(rec.recordType));
            storeBe16(out + 2, rec.flags);
            storeBe32(out + 4, rec.reserved1);
            storeBe32(out + 8, rec.fileId);
            storeBe32(out + 12, rec.createDate);
            storeBe32(out + 16, rec.contentModDate);
            storeBe32(out + 20, rec.attributeModDate);
            storeBe32(out + 24, rec.accessDate);
            storeBe32(out + 28, rec.backupDate);
            writeBsdInfo(out + 32, rec.permissions);
            std::memcpy(out + 48, rec.userInfo.data(), kFinderInfoSize);
            std::memcpy(out + 64, rec.finderInfo.data(), kFinderInfoSize);
            storeBe32(out + 80, rec.textEncoding);
            storeBe32(out + 84, rec.reserved2);
            writeForkData(out + 88, rec.dataFork);
            writeForkData(out + 168, rec.resourceFork);
            outLen = kCatalogFileRecordSize;
            return kFsOk;
        }

        std::int32_t Catalog::decodeThreadRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                 CatalogThreadRecord &out)
        {
            if (data == nullptr || dataLen < kCatalogThreadMinSize)
            {
                return kFsErrCorrupt;
            }
            out.recordType = static_cast<std::int16_t>(loadBe16(data + 0));
            out.reserved = loadBe16(data + 2);
            out.parentId = loadBe32(data + 4);
            out.nameLen = loadBe16(data + 8);
            if (out.nameLen > kMaxUtf16Name || kCatalogThreadMinSize + out.nameLen * 2 > dataLen)
            {
                return kFsErrCorrupt;
            }
            for (std::uint16_t i = 0; i < out.nameLen; ++i)
            {
                out.nameBe[i] = loadBe16(data + 10 + i * 2);
            }
            return kFsOk;
        }

        std::int32_t Catalog::encodeThreadRecord(const CatalogThreadRecord &rec, std::uint8_t *out,
                                                 std::uint16_t outMax, std::uint16_t &outLen)
        {
            if (rec.nameLen > kMaxUtf16Name)
            {
                return kFsErrInvalid;
            }
            const std::uint16_t need =
                static_cast<std::uint16_t>(kCatalogThreadMinSize + rec.nameLen * 2);
            if (out == nullptr || outMax < need)
            {
                return kFsErrInvalid;
            }
            std::memset(out, 0, need);
            storeBe16(out + 0, static_cast<std::uint16_t>(rec.recordType));
            storeBe16(out + 2, rec.reserved);
            storeBe32(out + 4, rec.parentId);
            storeBe16(out + 8, rec.nameLen);
            for (std::uint16_t i = 0; i < rec.nameLen; ++i)
            {
                storeBe16(out + 10 + i * 2, rec.nameBe[i]);
            }
            outLen = need;
            return kFsOk;
        }

        std::int32_t Catalog::adjustValence(std::uint32_t folderCnid, std::int32_t delta)
        {
            // CNID 1 is the parent of the root folder, not a folder itself, so it has
            // no record to update.
            if (folderCnid == kCnRootParent || delta == 0)
            {
                return kFsOk;
            }

            CatalogThreadRecord tr{};
            const std::int32_t lt = lookupThread(folderCnid, tr);
            if (lt != kFsOk)
            {
                return lt;
            }

            CatalogLookupResult lr{};
            const std::int32_t lk = lookupUtf16(tr.parentId, tr.nameBe.data(), tr.nameLen, lr);
            if (lk != kFsOk)
            {
                return lk;
            }

            if (lr.recordType != kCatalogFolderRecord)
            {
                return kFsErrCorrupt;
            }

            CatalogFolderRecord fr{};
            const std::int32_t dr = decodeFolderRecord(lr.recordBuf, lr.recordLen, fr);
            if (dr != kFsOk)
            {
                return dr;
            }

            if (delta < 0 && fr.valence == 0)
            {
                return kFsErrCorrupt;
            }
            fr.valence = static_cast<std::uint32_t>(static_cast<std::int64_t>(fr.valence) + delta);
            fr.contentModDate = MacTime::now();

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeCatalogKey(tr.parentId, tr.nameBe.data(), tr.nameLen, m_keyScratch.data(),
                                 static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            std::uint16_t recLen = 0;
            const std::int32_t er = encodeFolderRecord(
                fr, m_recScratch.data(), static_cast<std::uint16_t>(m_recScratch.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            CatalogCompareCtx ctx{m_caseSensitive};
            return m_tree->replaceRecordData(m_keyScratch.data(), keyLen, m_recScratch.data(),
                                             recLen, catalogKeyCompare, &ctx);
        }

        std::int32_t Catalog::insertEntry(std::uint32_t parentCnid, const std::uint16_t *nameBe,
                                          std::uint16_t nameLen, const std::uint8_t *rec,
                                          std::uint16_t recLen, std::uint32_t cnid,
                                          std::int16_t threadType)
        {
            if (m_tree == nullptr || rec == nullptr)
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
            const std::int32_t ir =
                m_tree->insert(m_keyScratch.data(), keyLen, rec, recLen, catalogKeyCompare, &ctx);
            if (ir != kFsOk)
            {
                return ir;
            }

            CatalogThreadRecord tr{};
            tr.recordType = threadType;
            tr.parentId = parentCnid;
            tr.nameLen = nameLen;
            for (std::uint16_t i = 0; i < nameLen; ++i)
            {
                tr.nameBe[i] = nameBe[i];
            }

            std::uint16_t tLen = 0;
            const std::int32_t et = encodeThreadRecord(
                tr, m_recScratch.data(), static_cast<std::uint16_t>(m_recScratch.size()), tLen);
            if (et != kFsOk)
            {
                return et;
            }

            // HFS+ thread key is (cnid, empty name) — never (cnid, entry name).
            // A zero-length name can never fail encodeCatalogKey's only
            // rejection (nameLen > kMaxUtf16Name).
            std::uint16_t threadKeyLen = 0;
            (void)encodeCatalogKey(cnid, nullptr, 0, m_keyScratch.data(),
                                   static_cast<std::uint16_t>(m_keyScratch.size()), threadKeyLen);

            const std::int32_t it =
                m_tree->insert(m_keyScratch.data(), threadKeyLen, m_recScratch.data(), tLen,
                               catalogKeyCompare, &ctx);
            if (it != kFsOk)
            {
                // Roll back the primary record: a file/folder entry with no
                // matching thread record breaks lookupThread()/rename()/fsck
                // for its CNID and leaves the parent's valence unadjusted for
                // an entry that would otherwise remain enumerable.
                // Best-effort: nameLen was already validated when the primary
                // record was encoded moments ago, so this cannot newly fail;
                // if it somehow did, the rollback below is simply skipped,
                // same as the already-best-effort remove() call it feeds.
                std::uint16_t primaryKeyLen = 0;
                (void)encodeCatalogKey(parentCnid, nameBe, nameLen, m_keyScratch.data(),
                                       static_cast<std::uint16_t>(m_keyScratch.size()),
                                       primaryKeyLen);
                (void)m_tree->remove(m_keyScratch.data(), primaryKeyLen, catalogKeyCompare, &ctx);
                return it;
            }

            return adjustValence(parentCnid, 1);
        }

        std::int32_t Catalog::createFile(std::uint32_t parentCnid, const char *utf8Name,
                                         std::uint32_t fileId, const ForkData &dataFork)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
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

            CatalogFileRecord fr{};
            fr.fileId = fileId;
            fr.createDate = MacTime::now();
            fr.contentModDate = fr.createDate;
            fr.attributeModDate = fr.createDate;
            fr.accessDate = fr.createDate;
            fr.textEncoding = kTextEncodingMacUnicode;
            fr.permissions = defaultFileBsdInfo();
            fr.dataFork = dataFork;

            std::array<std::uint8_t, kCatalogFileRecordSize> rec{};
            std::uint16_t recLen = 0;
            const std::int32_t er =
                encodeFileRecord(fr, rec.data(), static_cast<std::uint16_t>(rec.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return insertEntry(parentCnid, m_nameScratch.data(), n, rec.data(), recLen, fileId,
                               kCatalogFileThreadRecord);
        }

        std::int32_t Catalog::createFileRecord(std::uint32_t parentCnid, const char *utf8Name,
                                               const CatalogFileRecord &rec)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }
            return createFileRecordUtf16(parentCnid, m_nameScratch.data(), n, rec);
        }

        std::int32_t Catalog::createFileRecordUtf16(std::uint32_t parentCnid,
                                                    const std::uint16_t *nameBe,
                                                    std::uint16_t nameLen,
                                                    const CatalogFileRecord &rec)
        {
            if (nameBe == nullptr || nameLen == 0)
            {
                return kFsErrInvalid;
            }

            CatalogLookupResult existing{};
            if (lookupUtf16(parentCnid, nameBe, nameLen, existing) == kFsOk)
            {
                return kFsErrExists;
            }

            std::array<std::uint8_t, kCatalogFileRecordSize> encoded{};
            std::uint16_t recLen = 0;
            const std::int32_t er = encodeFileRecord(
                rec, encoded.data(), static_cast<std::uint16_t>(encoded.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return insertEntry(parentCnid, nameBe, nameLen, encoded.data(), recLen, rec.fileId,
                               kCatalogFileThreadRecord);
        }

        std::int32_t Catalog::createFolderRecordUtf16(std::uint32_t parentCnid,
                                                      const std::uint16_t *nameBe,
                                                      std::uint16_t nameLen,
                                                      const CatalogFolderRecord &rec)
        {
            if (nameBe == nullptr || nameLen == 0)
            {
                return kFsErrInvalid;
            }

            CatalogLookupResult existing{};
            if (lookupUtf16(parentCnid, nameBe, nameLen, existing) == kFsOk)
            {
                return kFsErrExists;
            }

            std::array<std::uint8_t, kCatalogFolderRecordSize> encoded{};
            std::uint16_t recLen = 0;
            const std::int32_t er = encodeFolderRecord(
                rec, encoded.data(), static_cast<std::uint16_t>(encoded.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return insertEntry(parentCnid, nameBe, nameLen, encoded.data(), recLen, rec.folderId,
                               kCatalogFolderThreadRecord);
        }

        std::int32_t Catalog::updateFileRecord(std::uint32_t parentCnid, const char *utf8Name,
                                               const CatalogFileRecord &rec)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }
            return updateFileRecordUtf16(parentCnid, m_nameScratch.data(), n, rec);
        }

        std::int32_t Catalog::updateFileRecordUtf16(std::uint32_t parentCnid,
                                                    const std::uint16_t *nameBe,
                                                    std::uint16_t nameLen,
                                                    const CatalogFileRecord &rec)
        {
            if (nameBe == nullptr || nameLen == 0)
            {
                return kFsErrInvalid;
            }

            CatalogLookupResult lr{};
            const std::int32_t lk = lookupUtf16(parentCnid, nameBe, nameLen, lr);
            if (lk != kFsOk)
            {
                return lk;
            }
            if (lr.recordType != kCatalogFileRecord)
            {
                return kFsErrIsDir;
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
            std::uint16_t recLen = 0;
            const std::int32_t er = encodeFileRecord(
                rec, m_recScratch.data(), static_cast<std::uint16_t>(m_recScratch.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return m_tree->replaceRecordData(m_keyScratch.data(), keyLen, m_recScratch.data(),
                                             recLen, catalogKeyCompare, &ctx);
        }

        std::int32_t Catalog::updateFolderRecord(std::uint32_t parentCnid, const char *utf8Name,
                                                 const CatalogFolderRecord &rec)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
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
            if (lr.recordType != kCatalogFolderRecord)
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
            const std::int32_t er = encodeFolderRecord(
                rec, m_recScratch.data(), static_cast<std::uint16_t>(m_recScratch.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return m_tree->replaceRecordData(m_keyScratch.data(), keyLen, m_recScratch.data(),
                                             recLen, catalogKeyCompare, &ctx);
        }

        std::int32_t Catalog::updateFileFork(std::uint32_t parentCnid, const char *utf8Name,
                                             const ForkData &dataFork)
        {
            return updateFileForks(parentCnid, utf8Name, dataFork, nullptr);
        }

        std::int32_t Catalog::updateFileForks(std::uint32_t parentCnid, const char *utf8Name,
                                              const ForkData &dataFork,
                                              const ForkData *resourceFork)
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
            if (resourceFork != nullptr)
            {
                fr.resourceFork = *resourceFork;
            }
            fr.contentModDate = MacTime::now();

            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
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
            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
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

            CatalogFolderRecord fr{};
            fr.folderId = folderId;
            fr.valence = 0;
            fr.createDate = MacTime::now();
            fr.contentModDate = fr.createDate;
            fr.attributeModDate = fr.createDate;
            fr.accessDate = fr.createDate;
            fr.textEncoding = kTextEncodingMacUnicode;
            fr.permissions = defaultDirBsdInfo();

            std::array<std::uint8_t, kCatalogFolderRecordSize> rec{};
            std::uint16_t recLen = 0;
            const std::int32_t er =
                encodeFolderRecord(fr, rec.data(), static_cast<std::uint16_t>(rec.size()), recLen);
            if (er != kFsOk)
            {
                return er;
            }

            return insertEntry(parentCnid, m_nameScratch.data(), n, rec.data(), recLen, folderId,
                               kCatalogFolderThreadRecord);
        }

        std::int32_t Catalog::remove(std::uint32_t parentCnid, const char *utf8Name,
                                     CatalogLookupResult *out)
        {
            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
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

            if (lr.recordType == kCatalogFolderRecord)
            {
                CatalogFolderRecord fr{};
                const std::int32_t dr = decodeFolderRecord(lr.recordBuf, lr.recordLen, fr);
                if (dr != kFsOk)
                {
                    return dr;
                }
                if (fr.valence != 0)
                {
                    return kFsErrNotEmpty;
                }
            }

            if (out != nullptr)
            {
                *out = lr;
            }

            const std::uint32_t cnid = lr.cnid;
            CatalogCompareCtx ctx{m_caseSensitive};

            std::uint16_t keyLen = 0;

            // Remove the thread record first: if this fails, the primary
            // record is untouched and the catalog is unchanged. Removing
            // them in the opposite order (as before) could delete the
            // primary record, then fail to remove its thread record,
            // leaving a dangling thread pointing at a now-nonexistent
            // entry with the parent's valence never decremented.
            if (lr.recordType == kCatalogFolderRecord || lr.recordType == kCatalogFileRecord)
            {
                // A zero-length name can never fail encodeCatalogKey's only
                // rejection (nameLen > kMaxUtf16Name).
                (void)encodeCatalogKey(cnid, nullptr, 0, m_keyScratch.data(),
                                       static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
                const std::int32_t tr =
                    m_tree->remove(m_keyScratch.data(), keyLen, catalogKeyCompare, &ctx);
                if (tr != kFsOk)
                {
                    return tr;
                }
            }

            // n is bounded by m_nameScratch's capacity (kMaxUtf16Name) via
            // utf8ToHfsPlusUtf16 above, and already succeeded through this
            // same bound in lookupUtf16 -- cannot newly fail here.
            (void)encodeCatalogKey(parentCnid, m_nameScratch.data(), n, m_keyScratch.data(),
                                   static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            const std::int32_t rr =
                m_tree->remove(m_keyScratch.data(), keyLen, catalogKeyCompare, &ctx);
            if (rr != kFsOk)
            {
                // Thread is already gone. Re-insert it so the surviving primary
                // remains reachable via lookupThread()/fsck; otherwise a failed
                // primary delete leaves a nameless CNID with no recovery path
                // short of remount+journal abort (which direct Catalog callers
                // may not have).
                if (lr.recordType == kCatalogFolderRecord || lr.recordType == kCatalogFileRecord)
                {
                    CatalogThreadRecord tr{};
                    tr.recordType = (lr.recordType == kCatalogFolderRecord)
                                        ? kCatalogFolderThreadRecord
                                        : kCatalogFileThreadRecord;
                    tr.parentId = parentCnid;
                    tr.nameLen = n;
                    for (std::uint16_t i = 0; i < n; ++i)
                    {
                        tr.nameBe[i] = m_nameScratch[i];
                    }
                    std::uint16_t tLen = 0;
                    if (encodeThreadRecord(tr, m_recScratch.data(),
                                           static_cast<std::uint16_t>(m_recScratch.size()),
                                           tLen) == kFsOk)
                    {
                        std::uint16_t threadKeyLen = 0;
                        (void)encodeCatalogKey(cnid, nullptr, 0, m_keyScratch.data(),
                                               static_cast<std::uint16_t>(m_keyScratch.size()),
                                               threadKeyLen);
                        (void)m_tree->insert(m_keyScratch.data(), threadKeyLen, m_recScratch.data(),
                                             tLen, catalogKeyCompare, &ctx);
                    }
                }
                return rr;
            }

            return adjustValence(parentCnid, -1);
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

            if (lr.recordType != kCatalogFileRecord && lr.recordType != kCatalogFolderRecord)
            {
                return kFsErrInvalid;
            }

            // Re-key the record verbatim so dates, Finder info, permissions and both
            // forks survive the move.
            std::array<std::uint8_t, kCatalogRecordMax> rec{};
            const std::uint16_t recLen = lr.recordLen;
            if (recLen > rec.size())
            {
                return kFsErrCorrupt;
            }
            std::memcpy(rec.data(), lr.recordBuf, recLen);
            const std::uint32_t cnid = lr.cnid;
            const std::int16_t threadType = (lr.recordType == kCatalogFileRecord)
                                                ? kCatalogFileThreadRecord
                                                : kCatalogFolderThreadRecord;

            const std::uint16_t n = UnicodeConverter::utf8ToHfsPlusUtf16(
                newUtf8Name, m_nameScratch.data(),
                static_cast<std::uint16_t>(m_nameScratch.size()));
            if (n == 0)
            {
                return kFsErrInvalid;
            }

            std::array<std::uint16_t, kMaxUtf16Name> newName{};
            for (std::uint16_t i = 0; i < n; ++i)
            {
                newName[i] = m_nameScratch[i];
            }

            // Preflight destination so a conflict never deletes the source first.
            // On a case-insensitive volume, renaming an entry to a different case
            // of its own name (e.g. "a.txt" -> "A.txt") makes this lookup find the
            // source itself (same cnid) rather than a genuine collision -- that
            // must not be rejected as kFsErrExists.
            CatalogLookupResult dest{};
            const std::int32_t destLk = lookup(newParentCnid, newUtf8Name, dest);
            if (destLk == kFsOk && dest.cnid != cnid)
            {
                return kFsErrExists;
            }
            if (destLk != kFsOk && destLk != kFsErrNotFound)
            {
                return destLk;
            }

            const std::uint16_t oldN = UnicodeConverter::utf8ToHfsPlusUtf16(
                utf8Name, m_nameScratch.data(), static_cast<std::uint16_t>(m_nameScratch.size()));
            if (oldN == 0)
            {
                return kFsErrInvalid;
            }
            std::array<std::uint16_t, kMaxUtf16Name> oldName{};
            for (std::uint16_t i = 0; i < oldN; ++i)
            {
                oldName[i] = m_nameScratch[i];
            }

            const std::int32_t rm = remove(parentCnid, utf8Name);
            if (rm != kFsOk)
            {
                return rm;
            }

            const std::int32_t ins =
                insertEntry(newParentCnid, newName.data(), n, rec.data(), recLen, cnid, threadType);
            if (ins != kFsOk)
            {
                // Best-effort rollback: restore the source entry under its old key.
                const std::int32_t rb = insertEntry(parentCnid, oldName.data(), oldN, rec.data(),
                                                    recLen, cnid, threadType);
                if (rb != kFsOk)
                {
                    // The rollback itself failed too (e.g. the volume is still
                    // full): the entry is now gone from both the old and new
                    // location, not merely "not moved". Report that distinctly
                    // rather than `ins`, which would misleadingly suggest the
                    // source is still intact under its old name.
                    return kFsErrCorrupt;
                }
                return ins;
            }
            return kFsOk;
        }

        std::int32_t Catalog::openDir(std::uint32_t parentCnid, CatalogDirCursor &cur)
        {
            cur = {};
            cur.parentCnid = parentCnid;
            if (m_tree == nullptr)
            {
                return kFsErrInvalid;
            }

            std::uint16_t keyLen = 0;
            const std::int32_t ek =
                encodeCatalogKey(parentCnid, nullptr, 0, m_keyScratch.data(),
                                 static_cast<std::uint16_t>(m_keyScratch.size()), keyLen);
            if (ek != kFsOk)
            {
                return ek;
            }

            CatalogCompareCtx cmpCtx{};
            cmpCtx.caseSensitive = m_caseSensitive;
            std::uint32_t nodeNum = 0;
            std::uint16_t recIndex = 0;
            bool found = false;
            const std::int32_t sr = m_tree->search(m_keyScratch.data(), keyLen, catalogKeyCompare,
                                                   &cmpCtx, nodeNum, recIndex, found);
            if (sr != kFsOk)
            {
                return sr;
            }

            if (nodeNum == 0)
            {
                cur.eof = true;
                cur.active = true;
                return kFsOk;
            }

            cur.nodeNum = nodeNum;
            cur.recordIndex = recIndex;
            cur.active = true;
            cur.eof = false;
            return kFsOk;
        }

        void Catalog::closeDir(CatalogDirCursor &cur)
        {
            cur = {};
        }

        std::int32_t Catalog::countChildren(std::uint32_t parentCnid, std::uint32_t &outCount)
        {
            outCount = 0;
            CatalogDirCursor cur{};
            const std::int32_t od = openDir(parentCnid, cur);
            if (od != kFsOk)
            {
                return od;
            }
            if (cur.eof)
            {
                closeDir(cur);
                return kFsOk;
            }

            // Bounds the leaf-chain walk against a corrupted/crafted fLink cycle
            // (BTree::nextRecord has no cycle detection of its own); a real
            // catalog can never legitimately have more leaf hops than nodes.
            constexpr std::uint32_t kMaxDirWalk = 65536;
            std::uint32_t walked = 0;
            for (;;)
            {
                if (++walked > kMaxDirWalk)
                {
                    closeDir(cur);
                    return kFsErrCorrupt;
                }
                const std::int32_t rn = m_tree->readNode(cur.nodeNum);
                if (rn != kFsOk)
                {
                    closeDir(cur);
                    return rn;
                }

                std::uint16_t keyLen = 0;
                const std::uint8_t *key = m_tree->recordKey(cur.recordIndex, keyLen);
                if (key == nullptr || keyLen < 6)
                {
                    closeDir(cur);
                    return kFsErrCorrupt;
                }

                const std::uint32_t parent = loadBe32(key);
                if (parent != cur.parentCnid)
                {
                    break;
                }

                std::uint16_t dataLen = 0;
                const std::uint8_t *data = m_tree->recordData(cur.recordIndex, dataLen);
                if (data == nullptr || dataLen < 2)
                {
                    closeDir(cur);
                    return kFsErrCorrupt;
                }
                const std::int16_t recType = static_cast<std::int16_t>(loadBe16(data));
                if (!isThreadRecord(recType) &&
                    (recType == kCatalogFolderRecord || recType == kCatalogFileRecord))
                {
                    ++outCount;
                }

                const std::int32_t nx = m_tree->nextRecord(cur.nodeNum, cur.recordIndex);
                if (nx == kFsErrNotFound)
                {
                    break;
                }
                if (nx != kFsOk)
                {
                    closeDir(cur);
                    return nx;
                }
            }

            closeDir(cur);
            return kFsOk;
        }

        std::int32_t Catalog::readDir(CatalogDirCursor &cur, DirEnt &out)
        {
            if (!cur.active || m_tree == nullptr)
            {
                return kFsErrInvalid;
            }
            if (cur.eof)
            {
                return kFsErrNotFound;
            }

            out = {};
            // Bounds the leaf-chain walk against a corrupted/crafted fLink cycle
            // (BTree::nextRecord has no cycle detection of its own); a real
            // catalog can never legitimately have more leaf hops than nodes.
            constexpr std::uint32_t kMaxDirWalk = 65536;
            std::uint32_t walked = 0;
            for (;;)
            {
                if (++walked > kMaxDirWalk)
                {
                    cur.eof = true;
                    return kFsErrCorrupt;
                }
                const std::int32_t rn = m_tree->readNode(cur.nodeNum);
                if (rn != kFsOk)
                {
                    return rn;
                }

                std::uint16_t keyLen = 0;
                const std::uint8_t *key = m_tree->recordKey(cur.recordIndex, keyLen);
                if (key == nullptr || keyLen < 6)
                {
                    return kFsErrCorrupt;
                }

                const std::uint32_t parent = loadBe32(key);
                if (parent != cur.parentCnid)
                {
                    cur.eof = true;
                    return kFsErrNotFound;
                }

                const std::uint16_t nameUnits = loadBe16(key + 4);
                std::uint16_t dataLen = 0;
                const std::uint8_t *data = m_tree->recordData(cur.recordIndex, dataLen);
                if (data == nullptr || dataLen < 2)
                {
                    return kFsErrCorrupt;
                }
                const std::int16_t recType = static_cast<std::int16_t>(loadBe16(data));

                // Advance cursor before returning so the next call continues.
                const std::int32_t nx = m_tree->nextRecord(cur.nodeNum, cur.recordIndex);
                if (nx == kFsErrNotFound)
                {
                    cur.eof = true;
                }
                else if (nx != kFsOk)
                {
                    return nx;
                }

                if (nameUnits == 0 || isThreadRecord(recType))
                {
                    if (cur.eof)
                    {
                        return kFsErrNotFound;
                    }
                    continue;
                }

                if (keyLen < static_cast<std::uint16_t>(6 + nameUnits * 2))
                {
                    return kFsErrCorrupt;
                }

                std::array<std::uint16_t, kMaxUtf16Name> nameBe{};
                if (nameUnits > kMaxUtf16Name)
                {
                    return kFsErrCorrupt;
                }
                for (std::uint16_t i = 0; i < nameUnits; ++i)
                {
                    nameBe[i] = loadBe16(key + 6 + i * 2);
                }
                const std::int32_t u8 = UnicodeConverter::utf16BeToUtf8(
                    nameBe.data(), nameUnits, out.name, kMaxDirEntNameLen);
                if (u8 < 0)
                {
                    return u8;
                }
                if (u8 == 0 || out.name[0] == '\0')
                {
                    // Unconvertible / empty display name — skip (still advanced).
                    if (cur.eof)
                    {
                        return kFsErrNotFound;
                    }
                    continue;
                }

                if (recType == kCatalogFolderRecord)
                {
                    CatalogFolderRecord fr{};
                    const std::int32_t dr = decodeFolderRecord(data, dataLen, fr);
                    if (dr != kFsOk)
                    {
                        return dr;
                    }
                    out.attributes = kAttrDirectory;
                    out.size = 0;
                    out.cnid = fr.folderId;
                    return kFsOk;
                }

                if (recType == kCatalogFileRecord)
                {
                    CatalogFileRecord fr{};
                    const std::int32_t dr = decodeFileRecord(data, dataLen, fr);
                    if (dr != kFsOk)
                    {
                        return dr;
                    }
                    out.attributes = kAttrArchive;
                    out.size = static_cast<std::uint32_t>(fr.dataFork.logicalSize > 0xFFFFFFFFull
                                                              ? 0xFFFFFFFFu
                                                              : fr.dataFork.logicalSize);
                    out.cnid = fr.fileId;
                    return kFsOk;
                }

                // Unknown record type under this parent — skip.
                if (cur.eof)
                {
                    return kFsErrNotFound;
                }
            }
        }

    }  // namespace hfsplus
}  // namespace fs
