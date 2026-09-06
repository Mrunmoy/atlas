#include "fs/FileSystem.h"
#include "fs/hfsplus/HfsPlusVolume.h"

#include "hal/ClockUs.h"

#include "msos/Latency.h"

namespace fs
{
    namespace
    {
        hfsplus::HfsPlusVolume s_volume;

        std::int32_t hfsBind(BlockDevice *dev)
        {
            return s_volume.bind(dev);
        }

        std::int32_t hfsMount()
        {
            return s_volume.mount();
        }

        std::int32_t hfsUnmount()
        {
            return s_volume.unmount();
        }

        std::int32_t hfsOpen(const char *path, std::uint32_t flags)
        {
            return s_volume.open(path, flags);
        }

        std::int32_t hfsClose(std::int32_t handle)
        {
            return s_volume.close(handle);
        }

        std::int32_t hfsRead(std::int32_t handle, std::uint8_t *buf, std::uint32_t count)
        {
            const std::uint32_t t0 = hal::clockUs();
            const std::int32_t rc = s_volume.read(handle, buf, count);
            msos::latencyStats().note(msos::LatTier::L2, msos::latElapsedUs(t0, hal::clockUs()));
            return rc;
        }

        std::int32_t hfsWrite(std::int32_t handle, const std::uint8_t *buf, std::uint32_t count)
        {
            const std::uint32_t t0 = hal::clockUs();
            const std::int32_t rc = s_volume.write(handle, buf, count);
            msos::latencyStats().note(msos::LatTier::L2, msos::latElapsedUs(t0, hal::clockUs()));
            return rc;
        }

        std::int32_t hfsSeek(std::int32_t handle, std::int32_t offset, std::uint32_t whence)
        {
            return s_volume.seek(handle, offset, whence);
        }

        std::int32_t hfsStat(const char *path, FileStat *out)
        {
            if (out == nullptr)
            {
                return kFsErrInvalid;
            }
            return s_volume.stat(path, *out);
        }

        std::int32_t hfsMkdir(const char *path)
        {
            return s_volume.mkdir(path);
        }

        std::int32_t hfsRemove(const char *path)
        {
            return s_volume.remove(path);
        }

        std::int32_t hfsFreeSpace(std::uint32_t *freeBytes)
        {
            if (freeBytes == nullptr)
            {
                return kFsErrInvalid;
            }
            return s_volume.freeSpace(*freeBytes);
        }

        std::int32_t hfsFormat()
        {
            return s_volume.format();
        }

        std::int32_t hfsOpendir(const char *path)
        {
            return s_volume.opendir(path);
        }

        std::int32_t hfsReaddir(std::int32_t dirHandle, DirEnt *out)
        {
            if (out == nullptr)
            {
                return kFsErrInvalid;
            }
            return s_volume.readdir(dirHandle, *out);
        }

        std::int32_t hfsClosedir(std::int32_t dirHandle)
        {
            return s_volume.closedir(dirHandle);
        }

        const VolumeOps kHfsPlusOps = {
            hfsBind,   hfsMount,  hfsUnmount, hfsOpen,     hfsClose,   hfsRead,
            hfsWrite,  hfsSeek,   hfsStat,    hfsMkdir,    hfsRemove,  hfsFreeSpace,
            hfsFormat, hfsOpendir, hfsReaddir, hfsClosedir,
        };

        std::int32_t registerHfsPlusBackend()
        {
            registerBackend(FileSystemType::HfsPlus, &kHfsPlusOps);
            return 0;
        }

        [[maybe_unused]] const std::int32_t s_registered = registerHfsPlusBackend();
    }  // namespace
}  // namespace fs

extern "C" __attribute__((used)) void msos_fs_register_hfsplus() {}
