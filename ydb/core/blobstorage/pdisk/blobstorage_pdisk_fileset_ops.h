#pragma once

#include "blobstorage_pdisk_fileset_format.h"

#include <ydb/library/pdisk_io/fileset_control.h>
#include <ydb/library/pdisk_io/filesystem_ops.h>

#include <util/generic/hash.h>
#include <util/generic/hash_set.h>
#include <util/generic/string.h>
#include <util/generic/vector.h>
#include <util/system/condvar.h>
#include <util/system/mutex.h>
#include <util/system/thread.h>
#include <util/generic/ptr.h>

#include <deque>
#include <functional>

namespace NKikimr {

enum class EFileSetChunkFileState {
    Absent,
    Creating,
    Ready,
    InUse,
    Retiring,
};

class TFileSetOps {
public:
    TFileSetOps(TString path, NPDisk::IFilesystemOps& ops = NPDisk::DefaultFilesystemOps());
    ~TFileSetOps();

    void SetGeometry(const NPDisk::TFileSetGeometry& geometry);
    const NPDisk::TFileSetGeometry& GetGeometry() const {
        return Geometry;
    }

    TString Reconcile(const TVector<ui32>& ownedChunks, bool readOnly);
    int CreateReadyChunk(ui32 chunkIdx);
    int EnsureReadyPool(ui32 targetReady);
    int RetireChunk(ui32 chunkIdx, bool keepReady);
    int SyncDataDir();

    bool IsReady(ui32 chunkIdx) const;
    bool HasFile(ui32 chunkIdx) const;
    ui32 ReadyCount() const;
    EFileSetChunkFileState GetState(ui32 chunkIdx) const;
    TVector<ui32> ReadyChunks() const;

    ui32 ReadyMinimum() const;
    ui32 ReadyMaximum() const;

    void StartWorker();
    void StopWorker();
    void RunSync(std::function<void()> fn);
    void Post(std::function<void()> fn);

private:
    void WorkerLoop();

    TString ChunkPath(ui32 chunkIdx) const;
    int SyncFile(const TString& path);
    int CheckAllocated(const TString& path) const;

    TString Path;
    NPDisk::IFilesystemOps& Ops;
    NPDisk::TFileSetGeometry Geometry;
    THashMap<ui32, EFileSetChunkFileState> States;
    TMutex WorkerMutex;
    TCondVar WorkerCond;
    std::deque<std::function<void()>> WorkerQueue;
    THolder<TThread> Worker;
    bool WorkerStop = false;
};

} // namespace NKikimr
