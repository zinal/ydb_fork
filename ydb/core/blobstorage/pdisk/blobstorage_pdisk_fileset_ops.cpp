#include "blobstorage_pdisk_fileset_ops.h"

#include <util/string/builder.h>

#include <fcntl.h>
#include <sys/stat.h>

namespace NKikimr {

TFileSetOps::TFileSetOps(TString path, NPDisk::IFilesystemOps& ops)
    : Path(std::move(path))
    , Ops(ops)
{}

TFileSetOps::~TFileSetOps() {
    StopWorker();
}

void TFileSetOps::SetGeometry(const NPDisk::TFileSetGeometry& geometry) {
    Geometry = geometry;
}

TString TFileSetOps::ChunkPath(ui32 chunkIdx) const {
    return Path + "/data/" + NPDisk::FileSetChunkName(chunkIdx);
}

int TFileSetOps::SyncFile(const TString& path) {
    int fd = -1;
    if (int err = Ops.Open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0, fd)) {
        return err;
    }
    int err = Ops.Fsync(fd);
    Ops.Close(fd);
    return err;
}

int TFileSetOps::CheckAllocated(const TString& path) const {
    struct stat st;
    if (int err = Ops.Stat(path, st)) {
        return err;
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) {
        return EINVAL;
    }
    if (ui64(st.st_size) != Geometry.ChunkSize) {
        return EINVAL;
    }
    if (ui64(st.st_blocks) * 512 < Geometry.ChunkSize) {
        return ENOSPC;
    }
    return 0;
}

int TFileSetOps::SyncDataDir() {
    int fd = -1;
    if (int err = Ops.Open(Path + "/data", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, fd)) {
        return err;
    }
    int err = Ops.Fsync(fd);
    Ops.Close(fd);
    return err;
}

ui32 TFileSetOps::ReadyMinimum() const {
    return 12;
}

ui32 TFileSetOps::ReadyMaximum() const {
    return 16;
}

bool TFileSetOps::IsReady(ui32 chunkIdx) const {
    auto it = States.find(chunkIdx);
    return it != States.end() && it->second == EFileSetChunkFileState::Ready;
}

bool TFileSetOps::HasFile(ui32 chunkIdx) const {
    auto it = States.find(chunkIdx);
    return it != States.end() && it->second != EFileSetChunkFileState::Absent;
}

ui32 TFileSetOps::ReadyCount() const {
    ui32 count = 0;
    for (const auto& [idx, state] : States) {
        if (state == EFileSetChunkFileState::Ready) {
            ++count;
        }
    }
    return count;
}

EFileSetChunkFileState TFileSetOps::GetState(ui32 chunkIdx) const {
    auto it = States.find(chunkIdx);
    return it == States.end() ? EFileSetChunkFileState::Absent : it->second;
}

TVector<ui32> TFileSetOps::ReadyChunks() const {
    TVector<ui32> ready;
    for (const auto& [idx, state] : States) {
        if (state == EFileSetChunkFileState::Ready) {
            ready.push_back(idx);
        }
    }
    return ready;
}

int TFileSetOps::CreateReadyChunk(ui32 chunkIdx) {
    TString path = ChunkPath(chunkIdx);
    int fd = -1;
    int flags = O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW;
    if (int err = Ops.Open(path, flags, 0600, fd)) {
        return err;
    }
    int err = Ops.Fallocate(fd, Geometry.ChunkSize);
    if (!err) {
        err = Ops.Fsync(fd);
    }
    Ops.Close(fd);
    if (err) {
        Ops.Unlink(path);
        return err;
    }
    if (int dirErr = SyncDataDir()) {
        return dirErr;
    }
    if (int checkErr = CheckAllocated(path)) {
        return checkErr;
    }
    States[chunkIdx] = EFileSetChunkFileState::Ready;
    return 0;
}

int TFileSetOps::EnsureReadyPool(ui32 targetReady) {
    if (!Geometry.ChunkSize) {
        return EINVAL;
    }
    const ui32 begin = Geometry.SystemChunks + Geometry.LogChunks + Geometry.MetadataChunks;
    for (ui32 idx = begin; idx < Geometry.TotalChunks && ReadyCount() < targetReady; ++idx) {
        if (GetState(idx) != EFileSetChunkFileState::Absent) {
            continue;
        }
        if (int err = CreateReadyChunk(idx)) {
            if (err == ENOSPC || err == EDQUOT) {
                return err;
            }
            return err;
        }
    }
    return 0;
}

int TFileSetOps::RetireChunk(ui32 chunkIdx, bool keepReady) {
    TString path = ChunkPath(chunkIdx);
    if (keepReady) {
        States[chunkIdx] = EFileSetChunkFileState::Ready;
        return 0;
    }
    if (int err = Ops.Unlink(path)) {
        if (err != ENOENT) {
            return err;
        }
    }
    if (int dirErr = SyncDataDir()) {
        return dirErr;
    }
    States[chunkIdx] = EFileSetChunkFileState::Absent;
    return 0;
}

TString TFileSetOps::Reconcile(const TVector<ui32>& ownedChunks, bool readOnly) {
    if (!Geometry.ChunkSize) {
        return "FileSet geometry is not set";
    }
    THashSet<ui32> owned(ownedChunks.begin(), ownedChunks.end());
    const ui32 begin = Geometry.SystemChunks + Geometry.LogChunks + Geometry.MetadataChunks;
    TVector<TString> names;
    if (int err = Ops.Listdir(Path + "/data", names)) {
        if (err != ENOENT) {
            return TStringBuilder() << "cannot list FileSet data directory, errno# " << err;
        }
    }

    THashSet<ui32> present;
    for (const auto& name : names) {
        ui32 idx = 0;
        if (name.size() != 8) {
            continue;
        }
        char* end = nullptr;
        unsigned long value = strtoul(name.c_str(), &end, 16);
        if (!end || *end) {
            continue;
        }
        idx = static_cast<ui32>(value);
        present.insert(idx);
        TString path = ChunkPath(idx);
        if (owned.contains(idx)) {
            if (int err = CheckAllocated(path)) {
                return TStringBuilder() << "owned FileSet chunk is not intact: " << name << " errno# " << err;
            }
            int fd = -1;
            if (Ops.Open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0, fd)) {
                return TStringBuilder() << "cannot open owned FileSet chunk " << name;
            }
            bool hasHole = false;
            bool shared = false;
            int ferr = Ops.Fiemap(fd, hasHole, shared);
            Ops.Close(fd);
            if (ferr) {
                return TStringBuilder() << "cannot inspect owned FileSet chunk " << name;
            }
            if (hasHole) {
                return TStringBuilder() << "owned FileSet chunk has an unexplained hole: " << name;
            }
            States[idx] = EFileSetChunkFileState::InUse;
            continue;
        }
        if (idx < begin || idx >= Geometry.TotalChunks) {
            continue;
        }
        if (readOnly) {
            States[idx] = EFileSetChunkFileState::Ready;
            continue;
        }
        if (int err = SyncFile(path)) {
            return TStringBuilder() << "cannot sync surviving FileSet chunk " << name << ", errno# " << err;
        }
        if (CheckAllocated(path)) {
            Ops.Unlink(path);
            States[idx] = EFileSetChunkFileState::Absent;
            continue;
        }
        States[idx] = EFileSetChunkFileState::Ready;
    }

    for (ui32 idx : owned) {
        if (!present.contains(idx)) {
            return TStringBuilder() << "owned FileSet chunk file is missing: " << NPDisk::FileSetChunkName(idx);
        }
    }

    if (!readOnly) {
        if (int err = SyncDataDir()) {
            return TStringBuilder() << "cannot sync FileSet data directory, errno# " << err;
        }
        if (int err = EnsureReadyPool(ReadyMinimum())) {
            if (err != ENOSPC && err != EDQUOT) {
                return TStringBuilder() << "cannot prepare FileSet READY pool, errno# " << err;
            }
        }
    }
    return {};
}

void TFileSetOps::StartWorker() {
    if (Worker) {
        return;
    }
    WorkerStop = false;
    Worker.Reset(new TThread([this]() { WorkerLoop(); }));
    Worker->Start();
}

void TFileSetOps::StopWorker() {
    {
        TGuard<TMutex> guard(WorkerMutex);
        WorkerStop = true;
        WorkerCond.BroadCast();
    }
    if (Worker) {
        Worker->Join();
        Worker.Reset();
    }
}

void TFileSetOps::RunSync(std::function<void()> fn) {
    if (!Worker) {
        fn();
        return;
    }
    TMutex doneMutex;
    TCondVar doneCond;
    bool done = false;
    Post([&]() {
        fn();
        TGuard<TMutex> guard(doneMutex);
        done = true;
        doneCond.Signal();
    });
    TGuard<TMutex> guard(doneMutex);
    while (!done) {
        doneCond.WaitI(doneMutex);
    }
}

void TFileSetOps::Post(std::function<void()> fn) {
    if (!Worker) {
        fn();
        return;
    }
    TGuard<TMutex> guard(WorkerMutex);
    WorkerQueue.push_back(std::move(fn));
    WorkerCond.Signal();
}

void TFileSetOps::WorkerLoop() {
    while (true) {
        std::function<void()> job;
        {
            TGuard<TMutex> guard(WorkerMutex);
            while (WorkerQueue.empty() && !WorkerStop) {
                WorkerCond.WaitI(WorkerMutex);
            }
            if (WorkerStop && WorkerQueue.empty()) {
                return;
            }
            job = std::move(WorkerQueue.front());
            WorkerQueue.pop_front();
        }
        job();
    }
}

} // namespace NKikimr
