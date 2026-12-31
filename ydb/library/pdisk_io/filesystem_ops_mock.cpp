#include "filesystem_ops_mock.h"

#include <cstring>

#include <fcntl.h>
#include <sys/file.h>

#include <util/folder/path.h>

namespace NKikimr::NPDisk {

int TMockFilesystemOps::MaybeFail(const TString& call) {
    auto it = FailNext.find(call);
    if (it != FailNext.end()) {
        int err = it->second;
        FailNext.erase(it);
        return err;
    }
    return 0;
}

TMockFilesystemOps::TNode* TMockFilesystemOps::Find(const TString& path) {
    auto it = Nodes.find(path);
    if (it == Nodes.end() || it->second.Deleted) {
        return nullptr;
    }
    return &it->second;
}

TString TMockFilesystemOps::DirName(const TString& path) const {
    return TFsPath(path).Parent().GetPath();
}

TString TMockFilesystemOps::BaseName(const TString& path) const {
    return TFsPath(path).GetName();
}

void TMockFilesystemOps::SetFreeBytes(ui64 bytes) {
    TGuard<TMutex> g(Mutex);
    FreeBytes = bytes;
}

void TMockFilesystemOps::Crash() {
    TGuard<TMutex> g(Mutex);
    TVector<TString> drop;
    for (auto& [path, node] : Nodes) {
        if (!node.ExistsDurable) {
            drop.push_back(path);
            continue;
        }
        node.Data = node.DurableData;
        node.Allocated = node.DurableAllocated;
        node.Unsynced = false;
        node.Deleted = false;
    }
    for (const auto& path : drop) {
        Nodes.erase(path);
    }
    Fds.clear();
    if (!DelayedFree) {
        FreeBytes += PendingFree;
        PendingFree = 0;
    }
}

int TMockFilesystemOps::Open(const TString& path, int flags, int mode, int& fd) {
    Y_UNUSED(mode);
    TGuard<TMutex> g(Mutex);
    if (int err = MaybeFail("open")) {
        return err;
    }
    TNode* node = Find(path);
    if (!node) {
        if (!(flags & O_CREAT)) {
            return ENOENT;
        }
        if (FreeInodes == 0) {
            return ENOSPC;
        }
        TNode created;
        created.Path = path;
        created.Unsynced = true;
        Nodes[path] = created;
        --FreeInodes;
        node = &Nodes[path];
    } else if ((flags & O_CREAT) && (flags & O_EXCL)) {
        return EEXIST;
    }
    fd = NextFd++;
    Fds[fd] = path;
    node->OpenCount++;
    return 0;
}

int TMockFilesystemOps::OpenAt(int dirFd, const TString& name, int flags, int mode, int& fd) {
    TGuard<TMutex> g(Mutex);
    auto it = Fds.find(dirFd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TString path = it->second + "/" + name;
    g.Release();
    return Open(path, flags, mode, fd);
}

int TMockFilesystemOps::Close(int fd) {
    TGuard<TMutex> g(Mutex);
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    if (TNode* node = Find(it->second)) {
        node->OpenCount--;
        if (node->Deleted && node->OpenCount <= 0) {
            if (DelayedFree) {
                PendingFree += node->Allocated;
            } else {
                FreeBytes += node->Allocated;
            }
            Nodes.erase(it->second);
        }
    }
    Fds.erase(it);
    Locks.erase(it->second);
    return 0;
}

int TMockFilesystemOps::Fsync(int fd) {
    TGuard<TMutex> g(Mutex);
    if (int err = MaybeFail("fsync")) {
        return err;
    }
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TNode* node = Find(it->second);
    if (!node) {
        return ENOENT;
    }
    node->DurableData = node->Data;
    node->DurableAllocated = node->Allocated;
    node->ExistsDurable = true;
    node->Unsynced = false;
    return 0;
}

int TMockFilesystemOps::Fdatasync(int fd) {
    return Fsync(fd);
}

int TMockFilesystemOps::Fallocate(int fd, ui64 size) {
    TGuard<TMutex> g(Mutex);
    if (int err = MaybeFail("fallocate")) {
        return err;
    }
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TNode* node = Find(it->second);
    if (!node) {
        return ENOENT;
    }
    if (size > node->Allocated) {
        ui64 need = size - node->Allocated;
        if (need > FreeBytes) {
            return ENOSPC;
        }
        FreeBytes -= need;
        node->Allocated = size;
    }
    if (node->Data.size() < size) {
        node->Data.resize(size);
    }
    node->Unsynced = true;
    return 0;
}

int TMockFilesystemOps::Ftruncate(int fd, ui64 size) {
    return Fallocate(fd, size);
}

int TMockFilesystemOps::Pwrite(int fd, const void* data, size_t size, ui64 offset) {
    TGuard<TMutex> g(Mutex);
    if (int err = MaybeFail("pwrite")) {
        return err;
    }
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TNode* node = Find(it->second);
    if (!node) {
        return ENOENT;
    }
    if (offset + size > node->Allocated && offset + size > FreeBytes + node->Allocated) {
        return ENOSPC;
    }
    if (node->Data.size() < offset + size) {
        node->Data.resize(offset + size);
    }
    memcpy(node->Data.begin() + offset, data, size);
    node->Unsynced = true;
    return 0;
}

int TMockFilesystemOps::Pread(int fd, void* data, size_t size, ui64 offset) {
    TGuard<TMutex> g(Mutex);
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TNode* node = Find(it->second);
    if (!node) {
        return ENOENT;
    }
    memset(data, 0, size);
    if (offset < node->Data.size()) {
        size_t n = Min(size, node->Data.size() - offset);
        memcpy(data, node->Data.data() + offset, n);
    }
    return 0;
}

int TMockFilesystemOps::Fstat(int fd, struct stat& st) {
    TGuard<TMutex> g(Mutex);
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TNode* node = Find(it->second);
    if (!node) {
        return ENOENT;
    }
    memset(&st, 0, sizeof(st));
    st.st_size = node->Data.size();
    st.st_blocks = (node->Allocated + 511) / 512;
    st.st_mode = node->Directory ? S_IFDIR | 0700 : S_IFREG | 0600;
    return 0;
}

int TMockFilesystemOps::Stat(const TString& path, struct stat& st) {
    TGuard<TMutex> g(Mutex);
    TNode* node = Find(path);
    if (!node) {
        return ENOENT;
    }
    memset(&st, 0, sizeof(st));
    st.st_size = node->Data.size();
    st.st_blocks = (node->Allocated + 511) / 512;
    st.st_mode = node->Directory ? S_IFDIR | 0700 : S_IFREG | 0600;
    return 0;
}

int TMockFilesystemOps::Statvfs(const TString& path, struct statvfs& st) {
    Y_UNUSED(path);
    TGuard<TMutex> g(Mutex);
    memset(&st, 0, sizeof(st));
    st.f_frsize = 4096;
    st.f_bsize = 4096;
    st.f_bavail = FreeBytes / 4096;
    st.f_bfree = st.f_bavail;
    st.f_blocks = CapacityBytes / 4096;
    st.f_favail = FreeInodes;
    st.f_ffree = FreeInodes;
    st.f_files = FreeInodes + Nodes.size();
    return 0;
}

int TMockFilesystemOps::Mkdir(const TString& path, int mode) {
    Y_UNUSED(mode);
    TGuard<TMutex> g(Mutex);
    if (Find(path)) {
        return 0;
    }
    TNode node;
    node.Path = path;
    node.Directory = true;
    node.ExistsDurable = true;
    Nodes[path] = node;
    return 0;
}

int TMockFilesystemOps::Unlink(const TString& path) {
    TGuard<TMutex> g(Mutex);
    if (int err = MaybeFail("unlink")) {
        return err;
    }
    TNode* node = Find(path);
    if (!node) {
        return ENOENT;
    }
    node->Deleted = true;
    node->Unsynced = true;
    if (node->OpenCount <= 0) {
        if (DelayedFree) {
            PendingFree += node->Allocated;
        } else {
            FreeBytes += node->Allocated;
        }
        ++FreeInodes;
        Nodes.erase(path);
    }
    return 0;
}

int TMockFilesystemOps::UnlinkAt(int dirFd, const TString& name) {
    TGuard<TMutex> g(Mutex);
    auto it = Fds.find(dirFd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TString path = it->second + "/" + name;
    g.Release();
    return Unlink(path);
}

int TMockFilesystemOps::Rename(const TString& from, const TString& to) {
    TGuard<TMutex> g(Mutex);
    TNode* node = Find(from);
    if (!node) {
        return ENOENT;
    }
    Nodes[to] = *node;
    Nodes[to].Path = to;
    Nodes.erase(from);
    return 0;
}

int TMockFilesystemOps::Flock(int fd, int operation) {
    TGuard<TMutex> g(Mutex);
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    if (operation & LOCK_UN) {
        Locks.erase(it->second);
        return 0;
    }
    if (Locks.contains(it->second)) {
        return EWOULDBLOCK;
    }
    Locks.insert(it->second);
    return 0;
}

int TMockFilesystemOps::Listdir(const TString& path, TVector<TString>& names) {
    TGuard<TMutex> g(Mutex);
    names.clear();
    TString prefix = path;
    if (!prefix.EndsWith("/")) {
        prefix += "/";
    }
    for (const auto& [nodePath, node] : Nodes) {
        if (node.Deleted) {
            continue;
        }
        if (nodePath.StartsWith(prefix)) {
            TString rest = nodePath.substr(prefix.size());
            if (rest && rest.find('/') == TString::npos) {
                names.push_back(rest);
            }
        }
    }
    return 0;
}

int TMockFilesystemOps::Fiemap(int fd, bool& hasHole, bool& shared) {
    TGuard<TMutex> g(Mutex);
    auto it = Fds.find(fd);
    if (it == Fds.end()) {
        return EBADF;
    }
    TNode* node = Find(it->second);
    if (!node) {
        return ENOENT;
    }
    hasHole = node->Allocated < node->Data.size();
    shared = false;
    return 0;
}

int TMockFilesystemOps::FallocateUnshare(int fd, ui64 size) {
    return Fallocate(fd, size);
}

} // namespace NKikimr::NPDisk
