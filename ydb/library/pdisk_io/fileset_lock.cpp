#include "fileset_lock.h"
#include "filesystem_ops.h"

#include <util/folder/path.h>
#include <util/generic/hash.h>
#include <util/string/builder.h>
#include <util/system/mutex.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace NKikimr::NPDisk {

namespace {

struct THeldLock {
    int Fd = -1;
    ui32 Refs = 0;
};

TMutex LockMutex;
THashMap<TString, THeldLock> HeldLocks;

TString CanonicalPath(const TString& path) {
    TFsPath fsPath(path);
    try {
        if (fsPath.Exists()) {
            return fsPath.RealPath().GetPath();
        }
        TFsPath parent = fsPath.Parent();
        if (parent && parent.Exists()) {
            return parent.RealPath().GetPath() + "/" + fsPath.GetName();
        }
    } catch (...) {
    }
    return fsPath.GetPath();
}

} // namespace

bool TFileSetDirectoryLock::Acquire(const TString& path, TString& error) {
    const TString key = CanonicalPath(path);
    TGuard<TMutex> guard(LockMutex);
    auto it = HeldLocks.find(key);
    if (it != HeldLocks.end()) {
        ++it->second.Refs;
        return true;
    }

    int fd = -1;
    if (int err = DefaultFilesystemOps().Open(key, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, fd)) {
        error = TStringBuilder() << "cannot open FileSet directory " << key.Quote() << ", errno# " << err;
        return false;
    }
    if (int err = DefaultFilesystemOps().Flock(fd, LOCK_EX | LOCK_NB)) {
        DefaultFilesystemOps().Close(fd);
        error = TStringBuilder() << "cannot lock FileSet directory " << key.Quote() << ", errno# " << err;
        return false;
    }
    HeldLocks[key] = THeldLock{fd, 1};
    return true;
}

void TFileSetDirectoryLock::Release(const TString& path) {
    const TString key = CanonicalPath(path);
    TGuard<TMutex> guard(LockMutex);
    auto it = HeldLocks.find(key);
    if (it == HeldLocks.end()) {
        return;
    }
    if (it->second.Refs > 1) {
        --it->second.Refs;
        return;
    }
    if (it->second.Fd >= 0) {
        DefaultFilesystemOps().Close(it->second.Fd);
    }
    HeldLocks.erase(it);
}

bool TFileSetDirectoryLock::IsHeld(const TString& path) {
    const TString key = CanonicalPath(path);
    TGuard<TMutex> guard(LockMutex);
    return HeldLocks.contains(key);
}

TFileSetDirectoryLockGuard::~TFileSetDirectoryLockGuard() {
    Release();
}

bool TFileSetDirectoryLockGuard::Acquire(const TString& path, TString& error) {
    Release();
    if (!TFileSetDirectoryLock::Acquire(path, error)) {
        return false;
    }
    Path = path;
    Held = true;
    return true;
}

void TFileSetDirectoryLockGuard::Release() {
    if (!Held) {
        return;
    }
    TFileSetDirectoryLock::Release(Path);
    Path.clear();
    Held = false;
}

} // namespace NKikimr::NPDisk
