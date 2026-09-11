#pragma once

#include "fs/hfsplus/OnDisk.h"

#include <array>
#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        // Shared FS scratch arena (.fatfs_buf on STM32F4 CCM; SRAM elsewhere).
        // B-tree split uses the first kMaxNodeSize bytes; LZFSE decode needs
        // ~47 KiB and is only practical on targets with CCM (F407); the
        // partial-block read-modify-write helper below also uses the first
        // kMaxAllocationBlockSize bytes. None of these three uses are ever
        // active at the same time (each is a tight, non-reentrant checkout:
        // populate, use, done, with no call into another consumer while
        // "checked out"), so sharing one arena is safe and avoids paying for
        // three separate multi-KiB buffers.
#ifndef MSOS_FS_CCM_SCRATCH_SIZE
#define MSOS_FS_CCM_SCRATCH_SIZE 48000
#endif
        static constexpr std::uint32_t kFsCcmScratchSize =
            static_cast<std::uint32_t>(MSOS_FS_CCM_SCRATCH_SIZE);
        extern std::uint8_t g_fsCcmScratch[kFsCcmScratchSize];

        // A partial-block read-modify-write needs a full block of scratch
        // (kMaxAllocationBlockSize, the largest legal HFS+ allocation block
        // size). Callers that used to declare this as a local
        // std::array<uint8_t, kMaxAllocationBlockSize> on the stack -- 8 KiB,
        // half of the 16 KiB fs-cli thread stack -- now borrow it from this
        // shared arena instead (SRAM has no room left for a second dedicated
        // 8 KiB buffer; see the FsCcmScratch.cpp linker-overflow history).
        //
        // Safe for the fork-DATA callers (Journal's block I/O, Attributes
        // fork I/O, ExtentMap::readForkData/writeForkData): none of them run
        // while a B-tree split has this arena's first kMaxNodeSize bytes
        // checked out as g_splitSource, and each checkout here is a tight
        // populate-use-done window with no call back into another consumer.
        //
        // NOT safe for ExtentMap::readFork/writeFork (the static overloads
        // BTree.cpp uses for B-TREE NODE I/O): when a B-tree's nodeSize is
        // smaller than the volume's blockSize (never true for this project's
        // own on-target format, but true for some small-nodeSize synthetic
        // host-test fixtures), node I/O is not block-aligned and would
        // recurse into this same helper *while* g_splitSource is still live
        // for the same arena -- those two call sites keep their own local
        // stack array instead.
        inline std::array<std::uint8_t, kMaxAllocationBlockSize> &fsIoScratch()
        {
            static_assert(kMaxAllocationBlockSize <= kFsCcmScratchSize,
                          "shared scratch arena too small for one I/O block");
            return *reinterpret_cast<std::array<std::uint8_t, kMaxAllocationBlockSize> *>(
                g_fsCcmScratch);
        }
    }
}
