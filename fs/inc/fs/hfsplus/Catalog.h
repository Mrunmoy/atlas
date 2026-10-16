#pragma once

// HFS+ catalog B-tree: lookup, path resolution, CRUD.
// Static scratch buffers; no heap.

#include "fs/Types.h"
#include "fs/hfsplus/BTree.h"
#include "fs/hfsplus/OnDisk.h"
#include "fs/hfsplus/Unicode.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        struct CatalogCompareCtx
        {
            bool caseSensitive = false;
        };

        // HFSPlusCatalogFolder, 88 bytes on disk (TN1150).
        struct CatalogFolderRecord
        {
            std::int16_t recordType = kCatalogFolderRecord;
            std::uint16_t flags = kCatalogThreadExistsMask;
            std::uint32_t valence = 0;
            std::uint32_t folderId = 0;
            std::uint32_t createDate = 0;
            std::uint32_t contentModDate = 0;
            std::uint32_t attributeModDate = 0;
            std::uint32_t accessDate = 0;
            std::uint32_t backupDate = 0;
            BsdInfo permissions{};
            FinderInfo userInfo{};
            FinderInfo finderInfo{};
            std::uint32_t textEncoding = 0;
            std::uint32_t reserved = 0;
        };

        // HFSPlusCatalogFile, 248 bytes on disk (TN1150).
        struct CatalogFileRecord
        {
            std::int16_t recordType = kCatalogFileRecord;
            std::uint16_t flags = kCatalogThreadExistsMask;
            std::uint32_t reserved1 = 0;
            std::uint32_t fileId = 0;
            std::uint32_t createDate = 0;
            std::uint32_t contentModDate = 0;
            std::uint32_t attributeModDate = 0;
            std::uint32_t accessDate = 0;
            std::uint32_t backupDate = 0;
            BsdInfo permissions{};
            FinderInfo userInfo{};
            FinderInfo finderInfo{};
            std::uint32_t textEncoding = 0;
            std::uint32_t reserved2 = 0;
            ForkData dataFork{};
            ForkData resourceFork{};
        };

        // HFSPlusCatalogThread: recordType, reserved u16, parentID, nodeName.
        struct CatalogThreadRecord
        {
            std::int16_t recordType = kCatalogFolderThreadRecord;
            std::uint16_t reserved = 0;
            std::uint32_t parentId = kCnRootFolder;
            std::uint16_t nameLen = 0;
            std::array<std::uint16_t, kMaxUtf16Name> nameBe{};
        };

        struct CatalogLookupResult
        {
            std::uint32_t cnid = 0;
            std::int16_t recordType = 0;
            std::uint8_t recordBuf[kCatalogRecordMax]{};
            std::uint16_t recordLen = 0;
        };

        // Cursor for listing children of one parent CNID (thread skipped).
        struct CatalogDirCursor
        {
            std::uint32_t parentCnid = 0;
            std::uint32_t nodeNum = 0;
            std::uint16_t recordIndex = 0;
            bool active = false;
            bool eof = false;
        };

        class Catalog
        {
        public:
            void bind(BTree *tree, bool caseSensitive);

            [[nodiscard]] std::int32_t lookup(std::uint32_t parentCnid, const char *utf8Name,
                                              CatalogLookupResult &out);

            [[nodiscard]] std::int32_t lookupUtf16(std::uint32_t parentCnid,
                                                   const std::uint16_t *nameBe,
                                                   std::uint16_t nameLen, CatalogLookupResult &out);

            // Looks up the (cnid, empty name) thread record that names a CNID.
            [[nodiscard]] std::int32_t lookupThread(std::uint32_t cnid, CatalogThreadRecord &out);

            [[nodiscard]] std::int32_t statPath(const char *utf8Path, FileStat &out,
                                                std::uint32_t &outCnid);

            [[nodiscard]] std::int32_t resolvePath(const char *utf8Path, std::uint32_t &outCnid);

            // Like resolvePath, but the final component must be a folder.
            [[nodiscard]] std::int32_t resolveDirPath(const char *utf8Path, std::uint32_t &outCnid);

            // Position cursor on the parent thread (or first child). readdir advances.
            [[nodiscard]] std::int32_t openDir(std::uint32_t parentCnid, CatalogDirCursor &cur);
            // Fills out with the next non-thread child. Returns kFsErrNotFound at end.
            [[nodiscard]] std::int32_t readDir(CatalogDirCursor &cur, DirEnt &out);
            void closeDir(CatalogDirCursor &cur);

            // Count non-thread children (includes Private Data / null-prefixed names).
            [[nodiscard]] std::int32_t countChildren(std::uint32_t parentCnid,
                                                     std::uint32_t &outCount);

            [[nodiscard]] std::int32_t createFile(std::uint32_t parentCnid, const char *utf8Name,
                                                  std::uint32_t fileId, const ForkData &dataFork);

            // Insert a fully-populated file/folder record (permissions, Finder info, forks).
            [[nodiscard]] std::int32_t createFileRecord(std::uint32_t parentCnid,
                                                        const char *utf8Name,
                                                        const CatalogFileRecord &rec);
            [[nodiscard]] std::int32_t createFileRecordUtf16(std::uint32_t parentCnid,
                                                             const std::uint16_t *nameBe,
                                                             std::uint16_t nameLen,
                                                             const CatalogFileRecord &rec);
            [[nodiscard]] std::int32_t createFolderRecordUtf16(std::uint32_t parentCnid,
                                                               const std::uint16_t *nameBe,
                                                               std::uint16_t nameLen,
                                                               const CatalogFolderRecord &rec);

            [[nodiscard]] std::int32_t updateFileRecord(std::uint32_t parentCnid,
                                                        const char *utf8Name,
                                                        const CatalogFileRecord &rec);
            [[nodiscard]] std::int32_t updateFileRecordUtf16(std::uint32_t parentCnid,
                                                             const std::uint16_t *nameBe,
                                                             std::uint16_t nameLen,
                                                             const CatalogFileRecord &rec);
            [[nodiscard]] std::int32_t updateFolderRecord(std::uint32_t parentCnid,
                                                          const char *utf8Name,
                                                          const CatalogFolderRecord &rec);

            // True when the record type is a folder or file thread record.
            [[nodiscard]] static bool isThreadRecord(std::int16_t recordType)
            {
                return recordType == kCatalogFolderThreadRecord ||
                       recordType == kCatalogFileThreadRecord;
            }

            [[nodiscard]] std::int32_t updateFileFork(std::uint32_t parentCnid,
                                                      const char *utf8Name,
                                                      const ForkData &dataFork);

            // Updates data fork and optionally resource fork (nullptr = leave rsrc unchanged).
            [[nodiscard]] std::int32_t updateFileForks(std::uint32_t parentCnid,
                                                       const char *utf8Name,
                                                       const ForkData &dataFork,
                                                       const ForkData *resourceFork);

            [[nodiscard]] std::int32_t mkdir(std::uint32_t parentCnid, const char *utf8Name,
                                             std::uint32_t folderId);

            // Looks up and returns the record before deleting. out may be nullptr.
            [[nodiscard]] std::int32_t remove(std::uint32_t parentCnid, const char *utf8Name,
                                              CatalogLookupResult *out = nullptr);

            [[nodiscard]] std::int32_t rename(std::uint32_t parentCnid, const char *utf8Name,
                                              std::uint32_t newParentCnid, const char *newUtf8Name);

            [[nodiscard]] static std::int32_t
            encodeCatalogKey(std::uint32_t parentCnid, const std::uint16_t *nameBe,
                             std::uint16_t nameLen, std::uint8_t *out, std::uint16_t outMax,
                             std::uint16_t &outLen);

            [[nodiscard]] static std::int32_t decodeFolderRecord(const std::uint8_t *data,
                                                                 std::uint16_t dataLen,
                                                                 CatalogFolderRecord &out);

            [[nodiscard]] static std::int32_t encodeFolderRecord(const CatalogFolderRecord &rec,
                                                                 std::uint8_t *out,
                                                                 std::uint16_t outMax,
                                                                 std::uint16_t &outLen);

            [[nodiscard]] static std::int32_t decodeFileRecord(const std::uint8_t *data,
                                                               std::uint16_t dataLen,
                                                               CatalogFileRecord &out);

            [[nodiscard]] static std::int32_t encodeFileRecord(const CatalogFileRecord &rec,
                                                               std::uint8_t *out,
                                                               std::uint16_t outMax,
                                                               std::uint16_t &outLen);

            [[nodiscard]] static std::int32_t decodeThreadRecord(const std::uint8_t *data,
                                                                 std::uint16_t dataLen,
                                                                 CatalogThreadRecord &out);

            [[nodiscard]] static std::int32_t encodeThreadRecord(const CatalogThreadRecord &rec,
                                                                 std::uint8_t *out,
                                                                 std::uint16_t outMax,
                                                                 std::uint16_t &outLen);

            static int catalogKeyCompare(const std::uint8_t *a, std::uint16_t aLen,
                                         const std::uint8_t *b, std::uint16_t bLen, void *ctx);

        private:
            // Inserts a folder/file record under (parentCnid, name) plus its
            // (cnid, empty name) thread record. Both go in or neither does.
            [[nodiscard]] std::int32_t insertEntry(std::uint32_t parentCnid,
                                                   const std::uint16_t *nameBe,
                                                   std::uint16_t nameLen, const std::uint8_t *rec,
                                                   std::uint16_t recLen, std::uint32_t cnid,
                                                   std::int16_t threadType);

            // Adds delta to a folder's valence (its immediate child count), which
            // fsck_hfs and Finder both validate.
            [[nodiscard]] std::int32_t adjustValence(std::uint32_t folderCnid, std::int32_t delta);

            [[nodiscard]] std::int32_t walkPath(const char *utf8Path, std::uint32_t &outCnid,
                                                bool wantDir);

            BTree *m_tree = nullptr;
            bool m_caseSensitive = false;
            std::array<std::uint16_t, kMaxUtf16Name> m_nameScratch{};
            std::array<std::uint8_t, kCatalogKeyMaxLength> m_keyScratch{};
            std::array<std::uint8_t, kCatalogRecordMax> m_recScratch{};
        };

    }  // namespace hfsplus
}  // namespace fs
