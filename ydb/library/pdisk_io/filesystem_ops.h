#pragma once

#include <util/generic/string.h>
#include <util/generic/vector.h>
#include <util/system/defaults.h>

#include <sys/stat.h>
#include <sys/statvfs.h>

namespace NKikimr::NPDisk {

// Every method returns 0 on success or a positive errno on failure.
class IFilesystemOps {
public:
    virtual ~IFilesystemOps() = default;

    virtual int Open(const TString& path, int flags, int mode, int& fd) = 0;
    virtual int OpenAt(int dirFd, const TString& name, int flags, int mode, int& fd) = 0;
    virtual int Close(int fd) = 0;
    virtual int Fsync(int fd) = 0;
    virtual int Fdatasync(int fd) = 0;
    virtual int Fallocate(int fd, ui64 size) = 0;
    virtual int Ftruncate(int fd, ui64 size) = 0;
    virtual int Pwrite(int fd, const void* data, size_t size, ui64 offset) = 0;
    virtual int Pread(int fd, void* data, size_t size, ui64 offset) = 0;
    virtual int Fstat(int fd, struct stat& st) = 0;
    virtual int Stat(const TString& path, struct stat& st) = 0;
    virtual int Statvfs(const TString& path, struct statvfs& st) = 0;
    virtual int Mkdir(const TString& path, int mode) = 0;
    virtual int Unlink(const TString& path) = 0;
    virtual int UnlinkAt(int dirFd, const TString& name) = 0;
    virtual int Rename(const TString& from, const TString& to) = 0;
    virtual int Flock(int fd, int operation) = 0;
    virtual int Listdir(const TString& path, TVector<TString>& names) = 0;
    virtual int Fiemap(int fd, bool& hasHole, bool& shared) = 0;
    virtual int FallocateUnshare(int fd, ui64 size) = 0;
};

IFilesystemOps& DefaultFilesystemOps();

} // namespace NKikimr::NPDisk
