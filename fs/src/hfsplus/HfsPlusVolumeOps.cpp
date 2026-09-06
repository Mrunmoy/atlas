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

        std::int32_t hfsListxattr(const char *path, char *buf, std::uint32_t bufSize)
        {
            return s_volume.listxattr(path, buf, bufSize);
        }

        std::int32_t hfsGetxattr(const char *path, const char *name, std::uint8_t *buf,
                                 std::uint32_t bufSize)
        {
            return s_volume.getxattr(path, name, buf, bufSize);
        }

        std::int32_t hfsSetxattr(const char *path, const char *name, const std::uint8_t *buf,
                                 std::uint32_t bufSize)
        {
            return s_volume.setxattr(path, name, buf, bufSize);
        }

        std::int32_t hfsRemovexattr(const char *path, const char *name)
        {
            return s_volume.removexattr(path, name);
        }

        std::int32_t hfsSymlink(const char *target, const char *linkPath)
        {
            return s_volume.symlink(target, linkPath);
        }

        std::int32_t hfsReadlink(const char *path, char *buf, std::uint32_t bufSize)
        {
            return s_volume.readlink(path, buf, bufSize);
        }

        std::int32_t hfsLink(const char *existingPath, const char *newPath)
        {
            return s_volume.link(existingPath, newPath);
        }

        std::int32_t hfsChmod(const char *path, std::uint16_t mode)
        {
            return s_volume.chmod(path, mode);
        }

        std::int32_t hfsChown(const char *path, std::uint32_t uid, std::uint32_t gid)
        {
            return s_volume.chown(path, uid, gid);
        }

        const VolumeOps kHfsPlusOps = {
            hfsBind,     hfsMount,   hfsUnmount, hfsOpen,     hfsClose,   hfsRead,
            hfsWrite,    hfsSeek,    hfsStat,    hfsMkdir,    hfsRemove,  hfsFreeSpace,
            hfsFormat,   hfsOpendir, hfsReaddir, hfsClosedir, hfsListxattr, hfsGetxattr,
            hfsSetxattr, hfsRemovexattr, hfsSymlink, hfsReadlink, hfsLink, hfsChmod,
            hfsChown,
        };

        std::int32_t registerHfsPlusBackend()
        {
            registerBackend(FileSystemType::HfsPlus, &kHfsPlusOps);
            return 0;
        }

        [[maybe_unused]] const std::int32_t s_registered = registerHfsPlusBackend();
    }  // namespace

    std::int32_t formatHfsPlus(bool caseSensitive)
    {
        return s_volume.format(caseSensitive);
    }
}  // namespace fs

extern "C" __attribute__((used)) void msos_fs_register_hfsplus() {}
