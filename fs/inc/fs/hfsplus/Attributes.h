#pragma once

// HFS+ Attributes File B-tree (TN1150 CNID 8): extended attributes.
// Keys: file CNID + UTF-16 BE name (+ startBlock). Inline data MVP;
// fork-data / extents record layouts are encoded for future use.
// Static scratch; no heap.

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
        class Attributes
        {
        public:
            void bind(BTree *tree);

            bool isBound() const
            {
                return m_tree != nullptr;
            }

            // Returns value size (>=0), or a negative kFsErr*.
            // bufSize==0 (or buf==nullptr): size query only.
            std::int32_t get(std::uint32_t fileId, const char *utf8Name, std::uint8_t *buf,
                             std::uint32_t bufSize);

            std::int32_t set(std::uint32_t fileId, const char *utf8Name, const std::uint8_t *data,
                             std::uint32_t dataLen);

            std::int32_t remove(std::uint32_t fileId, const char *utf8Name);

            // NUL-separated UTF-8 names. bufSize==0: size query. Returns bytes
            // needed/written (including trailing NULs), or negative error.
            std::int32_t list(std::uint32_t fileId, char *buf, std::uint32_t bufSize);

            static std::int32_t encodeAttrKey(std::uint32_t fileId, std::uint32_t startBlock,
                                              const std::uint16_t *nameBe, std::uint16_t nameLen,
                                              std::uint8_t *out, std::uint16_t outMax,
                                              std::uint16_t &outLen);

            static std::int32_t encodeInlineRecord(const std::uint8_t *data, std::uint32_t dataLen,
                                                   std::uint8_t *out, std::uint16_t outMax,
                                                   std::uint16_t &outLen);

            static std::int32_t decodeInlineRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                   const std::uint8_t *&outData,
                                                   std::uint32_t &outSize);

            // Sketched for large attrs (M12 MVP does not allocate forks).
            static std::int32_t encodeForkDataRecord(const ForkData &fork, std::uint8_t *out,
                                                     std::uint16_t outMax, std::uint16_t &outLen);

            static std::int32_t decodeForkDataRecord(const std::uint8_t *data, std::uint16_t dataLen,
                                                     ForkData &out);

            static int attrKeyCompare(const std::uint8_t *a, std::uint16_t aLen,
                                      const std::uint8_t *b, std::uint16_t bLen, void *ctx);

        private:
            std::int32_t nameToUtf16(const char *utf8Name, std::uint16_t &outLen);
            std::int32_t lookup(std::uint32_t fileId, const std::uint16_t *nameBe,
                                std::uint16_t nameLen, std::uint32_t &nodeNum,
                                std::uint16_t &recIndex, bool &found);

            BTree *m_tree = nullptr;
            std::array<std::uint16_t, kMaxAttrNameLen> m_nameScratch{};
            std::array<std::uint8_t, kAttrKeyMaxLength> m_keyScratch{};
            std::array<std::uint8_t, kAttrInlineRecordMax> m_recScratch{};
        };

    }  // namespace hfsplus
}  // namespace fs
