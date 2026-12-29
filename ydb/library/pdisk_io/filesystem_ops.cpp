#include "filesystem_ops.h"

#include <util/generic/singleton.h>

#include <util/generic/hash.h>
#include <util/generic/hash_set.h>
#include <util/system/mutex.h>
#include <util/system/yassert.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cstring>

namespace NKikimr::NPDisk {

namespace {

int ErrnoOrZero(int rc) {
    return rc < 0 ? errno : 0;
}

class TLinuxFilesystemOps : public IFilesystemOps {
public:
    int Open(const TString& path, int flags, int mode, int& fd) override {
        fd = ::open(path.c_str(), flags, mode);
        return fd < 0 ? errno : 0;
    }

    int OpenAt(int dirFd, const TString& name, int flags, int mode, int& fd) override {
        fd = ::openat(dirFd, name.c_str(), flags, mode);
        return fd < 0 ? errno : 0;
    }

    int Close(int fd) override {
        return ErrnoOrZero(::close(fd));
    }

    int Fsync(int fd) override {
        return ErrnoOrZero(::fsync(fd));
    }

    int Fdatasync(int fd) override {
        return ErrnoOrZero(::fdatasync(fd));
    }

    int Fallocate(int fd, ui64 size) override {
        return ErrnoOrZero(::fallocate(fd, 0, 0, static_cast<off_t>(size)));
    }

    int Ftruncate(int fd, ui64 size) override {
        return ErrnoOrZero(::ftruncate(fd, static_cast<off_t>(size)));
    }

    int Pwrite(int fd, const void* data, size_t size, ui64 offset) override {
        ssize_t written = ::pwrite(fd, data, size, static_cast<off_t>(offset));
        if (written < 0) {
            return errno;
        }
        return written == static_cast<ssize_t>(size) ? 0 : EIO;
    }

    int Pread(int fd, void* data, size_t size, ui64 offset) override {
        ssize_t got = ::pread(fd, data, size, static_cast<off_t>(offset));
        if (got < 0) {
            return errno;
        }
        return got == static_cast<ssize_t>(size) ? 0 : EIO;
    }

    int Fstat(int fd, struct stat& st) override {
        return ErrnoOrZero(::fstat(fd, &st));
    }

    int Stat(const TString& path, struct stat& st) override {
        return ErrnoOrZero(::stat(path.c_str(), &st));
    }

    int Statvfs(const TString& path, struct statvfs& st) override {
        return ErrnoOrZero(::statvfs(path.c_str(), &st));
    }

    int Mkdir(const TString& path, int mode) override {
        if (::mkdir(path.c_str(), mode) == 0 || errno == EEXIST) {
            return 0;
        }
        return errno;
    }

    int Unlink(const TString& path) override {
        return ErrnoOrZero(::unlink(path.c_str()));
    }

    int UnlinkAt(int dirFd, const TString& name) override {
        return ErrnoOrZero(::unlinkat(dirFd, name.c_str(), 0));
    }

    int Rename(const TString& from, const TString& to) override {
        return ErrnoOrZero(::rename(from.c_str(), to.c_str()));
    }

    int Flock(int fd, int operation) override {
        return ErrnoOrZero(::flock(fd, operation));
    }

    int Listdir(const TString& path, TVector<TString>& names) override {
        names.clear();
        DIR* dir = ::opendir(path.c_str());
        if (!dir) {
            return errno;
        }
        while (dirent* ent = ::readdir(dir)) {
            TString name = ent->d_name;
            if (name != "." && name != "..") {
                names.push_back(name);
            }
        }
        ::closedir(dir);
        return 0;
    }

    int Fiemap(int fd, bool& hasHole, bool& shared) override {
        hasHole = false;
        shared = false;
        struct stat st;
        if (int err = Fstat(fd, st)) {
            return err;
        }
        if (st.st_size == 0) {
            return 0;
        }
        constexpr ui32 maxExtents = 256;
        TVector<char> buf(sizeof(fiemap) + maxExtents * sizeof(fiemap_extent));
        auto* fmap = reinterpret_cast<fiemap*>(buf.data());
        ui64 covered = 0;
        ui64 start = 0;
        const ui64 size = st.st_size;
        while (start < size) {
            memset(fmap, 0, buf.size());
            fmap->fm_start = start;
            fmap->fm_length = size - start;
            fmap->fm_flags = FIEMAP_FLAG_SYNC;
            fmap->fm_extent_count = maxExtents;
            if (::ioctl(fd, FS_IOC_FIEMAP, fmap) < 0) {
                return errno;
            }
            if (fmap->fm_mapped_extents == 0) {
                break;
            }
            auto* extents = reinterpret_cast<fiemap_extent*>(fmap + 1);
            for (ui32 i = 0; i < fmap->fm_mapped_extents; ++i) {
                if (extents[i].fe_logical > start) {
                    hasHole = true;
                }
                covered += extents[i].fe_length;
                start = extents[i].fe_logical + extents[i].fe_length;
                if (extents[i].fe_flags & FIEMAP_EXTENT_SHARED) {
                    shared = true;
                }
                if (extents[i].fe_flags & FIEMAP_EXTENT_LAST) {
                    start = size;
                    break;
                }
            }
        }
        hasHole = hasHole || covered < size || (st.st_blocks * 512ull) < size;
        return 0;
    }

    int FallocateUnshare(int fd, ui64 size) override {
#ifdef FALLOC_FL_UNSHARE_RANGE
        int rc = ::fallocate(fd, FALLOC_FL_UNSHARE_RANGE, 0, static_cast<off_t>(size));
        if (rc < 0 && errno == EOPNOTSUPP) {
            return 0;
        }
        return ErrnoOrZero(rc);
#else
        Y_UNUSED(fd);
        Y_UNUSED(size);
        return 0;
#endif
    }
};

} // namespace

IFilesystemOps& DefaultFilesystemOps() {
    return *Singleton<TLinuxFilesystemOps>();
}

} // namespace NKikimr::NPDisk
