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

        struct CatalogFolderRecord
        {
            std::uint16_t recordType = kCatalogFolderRecord;
            std::uint16_t flags = 0;
            std::uint32_t valence = 0;
            std::uint32_t folderId = 0;
            std::uint32_t createDate = 0;
            std::uint32_t contentModDate = 0;
            std::uint32_t attributeModDate = 0;
            std::uint32_t accessDate = 0;
            std::uint32_t backupDate = 0;
        };

        struct CatalogFileRecord
        {
            std::uint16_t recordType = kCatalogFileRecord;
            std::uint16_t flags = 0;
            std::uint32_t fileId = 0;
            std::uint32_t createDate = 0;
            std::uint32_t contentModDate = 0;
            std::uint32_t attributeModDate = 0;
            std::uint32_t accessDate = 0;
            std::uint32_t backupDate = 0;
            ForkData dataFork{};
        };

        struct CatalogThreadRecord
        {
            std::uint16_t recordType = kCatalogThreadRecord;
            std::uint32_t reserved = 0;
            std::uint32_t parentId = kCnRootFolder;
            std::uint16_t nameLen = 0;
            std::array<std::uint16_t, kMaxUtf16Name> nameBe{};
        };

        struct CatalogLookupResult
        {
            std::uint32_t cnid = 0;
            std::int16_t recordType = 0;
            std::uint8_t recordBuf[512]{};
            std::uint16_t recordLen = 0;
        };

        class Catalog
        {
        public:
            void bind(BTree *tree, bool caseSensitive);

            std::int32_t lookup(std::uint32_t parentCnid, const char *utf8Name,
                                CatalogLookupResult &out);

            std::int32_t statPath(const char *utf8Path, FileStat &out, std::uint32_t &outCnid);

            std::int32_t resolvePath(const char *utf8Path, std::uint32_t &outCnid);

            std::int32_t createFile(std::uint32_t parentCnid, const char *utf8Name,
                                    std::uint32_t fileId, const ForkData &dataFork);

            std::int32_t updateFileFork(std::uint32_t parentCnid, const char *utf8Name,
                                        const ForkData &dataFork);

            std::int32_t mkdir(std::uint32_t parentCnid, const char *utf8Name,
                               std::uint32_t folderId);

            // Looks up and returns the record before deleting. out may be nullptr.
            std::int32_t remove(std::uint32_t parentCnid, const char *utf8Name,
                                CatalogLookupResult *out = nullptr);

            std::int32_t rename(std::uint32_t parentCnid, const char *utf8Name,
                                std::uint32_t newParentCnid, const char *newUtf8Name);

            static std::int32_t encodeCatalogKey(std::uint32_t parentCnid,
                                                 const std::uint16_t *nameBe, std::uint16_t nameLen,
                                                 std::uint8_t *out, std::uint16_t outMax,
                                                 std::uint16_t &outLen);

            static std::int32_t decodeFolderRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                   CatalogFolderRecord &out);

            static std::int32_t encodeFolderRecord(const CatalogFolderRecord &rec,
                                                   std::uint8_t *out, std::uint16_t outMax,
                                                   std::uint16_t &outLen);

            static std::int32_t decodeFileRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                 CatalogFileRecord &out);

            static std::int32_t encodeFileRecord(const CatalogFileRecord &rec, std::uint8_t *out,
                                                 std::uint16_t outMax, std::uint16_t &outLen);

            static std::int32_t decodeThreadRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                   CatalogThreadRecord &out);

            static std::int32_t encodeThreadRecord(const CatalogThreadRecord &rec,
                                                   std::uint8_t *out, std::uint16_t outMax,
                                                   std::uint16_t &outLen);

            static int catalogKeyCompare(const std::uint8_t *a, std::uint16_t aLen,
                                         const std::uint8_t *b, std::uint16_t bLen, void *ctx);

        private:
            std::int32_t lookupUtf16(std::uint32_t parentCnid, const std::uint16_t *nameBe,
                                     std::uint16_t nameLen, CatalogLookupResult &out);

            std::int32_t walkPath(const char *utf8Path, std::uint32_t &outCnid, bool wantDir);

            BTree *m_tree = nullptr;
            bool m_caseSensitive = false;
            std::array<std::uint16_t, kMaxUtf16Name> m_nameScratch{};
            std::array<std::uint8_t, 520> m_keyScratch{};
            std::array<std::uint8_t, 512> m_recScratch{};
        };

    }  // namespace hfsplus
}  // namespace fs
