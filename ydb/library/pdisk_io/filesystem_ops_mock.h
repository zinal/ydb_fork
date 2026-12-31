#pragma once

#include "filesystem_ops.h"

#include <util/generic/hash.h>
#include <util/generic/hash_set.h>
#include <util/system/mutex.h>

namespace NKikimr::NPDisk {

class TMockFilesystemOps : public IFilesystemOps {
public:
    ui64 CapacityBytes = 1ull << 30;
    ui64 FreeBytes = 1ull << 30;
    ui64 FreeInodes = 100000;
    bool DelayedFree = false;
    THashMap<TString, int> FailNext;

    int Open(const TString& path, int flags, int mode, int& fd) override;
    int OpenAt(int dirFd, const TString& name, int flags, int mode, int& fd) override;
    int Close(int fd) override;
    int Fsync(int fd) override;
    int Fdatasync(int fd) override;
    int Fallocate(int fd, ui64 size) override;
    int Ftruncate(int fd, ui64 size) override;
    int Pwrite(int fd, const void* data, size_t size, ui64 offset) override;
    int Pread(int fd, void* data, size_t size, ui64 offset) override;
    int Fstat(int fd, struct stat& st) override;
    int Stat(const TString& path, struct stat& st) override;
    int Statvfs(const TString& path, struct statvfs& st) override;
    int Mkdir(const TString& path, int mode) override;
    int Unlink(const TString& path) override;
    int UnlinkAt(int dirFd, const TString& name) override;
    int Rename(const TString& from, const TString& to) override;
    int Flock(int fd, int operation) override;
    int Listdir(const TString& path, TVector<TString>& names) override;
    int Fiemap(int fd, bool& hasHole, bool& shared) override;
    int FallocateUnshare(int fd, ui64 size) override;

    void Crash();
    void SetFreeBytes(ui64 bytes);

private:
    struct TNode {
        TString Path;
        bool Directory = false;
        TString Data;
        ui64 Allocated = 0;
        bool Unsynced = false;
        TString DurableData;
        ui64 DurableAllocated = 0;
        bool ExistsDurable = false;
        int OpenCount = 0;
        bool Deleted = false;
    };

    TMutex Mutex;
    THashMap<TString, TNode> Nodes;
    THashMap<int, TString> Fds;
    THashSet<TString> Locks;
    int NextFd = 100;
    ui64 PendingFree = 0;

    int MaybeFail(const TString& call);
    TNode* Find(const TString& path);
    TString DirName(const TString& path) const;
    TString BaseName(const TString& path) const;
};

} // namespace NKikimr::NPDisk
