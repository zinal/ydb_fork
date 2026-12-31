#pragma once

#include <util/generic/string.h>

namespace NKikimr::NPDisk {

// Process-wide exclusive lock on a FileSet directory. Nested Acquire calls from
// the same process succeed, so a formatter or re-encryption worker can reopen
// the directory while the actor still holds the lock across Stop().
class TFileSetDirectoryLock {
public:
    static bool Acquire(const TString& path, TString& error);
    static void Release(const TString& path);
    static bool IsHeld(const TString& path);
};

class TFileSetDirectoryLockGuard {
public:
    TFileSetDirectoryLockGuard() = default;
    ~TFileSetDirectoryLockGuard();

    TFileSetDirectoryLockGuard(const TFileSetDirectoryLockGuard&) = delete;
    TFileSetDirectoryLockGuard& operator=(const TFileSetDirectoryLockGuard&) = delete;

    bool Acquire(const TString& path, TString& error);
    void Release();
    bool IsHeld() const {
        return Held;
    }

private:
    TString Path;
    bool Held = false;
};

} // namespace NKikimr::NPDisk
