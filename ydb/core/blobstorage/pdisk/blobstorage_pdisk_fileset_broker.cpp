#include "blobstorage_pdisk_fileset_broker.h"

#include <util/generic/algorithm.h>
#include <util/generic/singleton.h>
#include <util/generic/vector.h>
#include <util/generic/ymath.h>

#include <sys/stat.h>
#include <sys/statvfs.h>

namespace NKikimr {

TFilesystemSpaceBroker& TFilesystemSpaceBroker::Instance() {
    return *Singleton<TFilesystemSpaceBroker>();
}

void TFilesystemSpaceBroker::Register(ui32 pdiskId, const TString& path, ui64 chunkSize, ui64 fixedBytes,
        ui64 physicalLimit, ui32 weight)
{
    TGuard<TMutex> guard(Mutex);
    auto& member = Members[pdiskId];
    member.Path = path;
    member.Sample.ChunkSize = chunkSize;
    member.Sample.FixedBytes = fixedBytes;
    member.Sample.PhysicalLimit = physicalLimit;
    member.Sample.Weight = weight ? weight : 1;
    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
        member.Dev = st.st_dev;
    }
    RefreshLocked();
}

void TFilesystemSpaceBroker::Unregister(ui32 pdiskId) {
    TGuard<TMutex> guard(Mutex);
    Members.erase(pdiskId);
    RefreshLocked();
}

void TFilesystemSpaceBroker::UpdateUsage(ui32 pdiskId, ui32 used, ui32 ready, ui32 creating, ui32 absent, ui32 pending) {
    TGuard<TMutex> guard(Mutex);
    auto it = Members.find(pdiskId);
    if (it == Members.end()) {
        return;
    }
    it->second.Sample.Used = used;
    it->second.Sample.Ready = ready;
    it->second.Sample.Creating = creating;
    it->second.Sample.Absent = absent;
    it->second.Sample.Pending = pending;
    RefreshLocked();
}

void TFilesystemSpaceBroker::NoteCreated(ui32 pdiskId, ui32 files) {
    TGuard<TMutex> guard(Mutex);
    auto it = Members.find(pdiskId);
    if (it == Members.end()) {
        return;
    }
    it->second.Sample.Pending = it->second.Sample.Pending > files ? it->second.Sample.Pending - files : 0;
    it->second.Sample.Ready += files;
    RefreshLocked();
}

TFileSetBrokerGrant TFilesystemSpaceBroker::GetGrant(ui32 pdiskId) {
    TGuard<TMutex> guard(Mutex);
    auto it = Members.find(pdiskId);
    return it == Members.end() ? TFileSetBrokerGrant{} : it->second.Grant;
}

void TFilesystemSpaceBroker::Refresh() {
    TGuard<TMutex> guard(Mutex);
    RefreshLocked();
}

void TFilesystemSpaceBroker::RefreshLocked() {
    THashMap<ui64, TVector<ui32>> groups;
    for (auto& [id, member] : Members) {
        struct statvfs vfs;
        member.Sample.StatOk = statvfs(member.Path.c_str(), &vfs) == 0;
        if (member.Sample.StatOk) {
            member.Sample.BytesFree = ui64(vfs.f_bavail) * ui64(vfs.f_frsize);
            member.Sample.FilesFree = vfs.f_files ? vfs.f_favail : Max<ui64>();
        } else {
            member.Sample.BytesFree = 0;
            member.Sample.FilesFree = 0;
        }
        groups[member.Dev].push_back(id);
    }

    for (auto& [dev, ids] : groups) {
        ui64 bytesFs = 0;
        ui64 filesFs = 0;
        ui64 pendingBytes = 0;
        ui64 pendingFiles = 0;
        ui64 reserve = 512ull << 20;
        for (ui32 id : ids) {
            const auto& sample = Members[id].Sample;
            if (sample.StatOk) {
                bytesFs = Max(bytesFs, sample.BytesFree);
                filesFs = Max(filesFs, sample.FilesFree);
            }
            pendingBytes += ui64(sample.Pending) * sample.ChunkSize;
            pendingFiles += sample.Pending;
            if (sample.StatOk) {
                reserve = Max(reserve, sample.BytesFree / 20);
            }
        }
        const ui64 availableBytes = Sub(bytesFs, reserve + pendingBytes);
        const ui64 availableFiles = Sub(filesFs, 1024 + pendingFiles);

        ui32 totalWeight = 0;
        for (ui32 id : ids) {
            totalWeight += Members[id].Sample.Weight;
        }
        if (!totalWeight) {
            totalWeight = 1;
        }

        for (ui32 id : ids) {
            auto& member = Members[id];
            const auto& sample = member.Sample;
            if (!sample.StatOk || !sample.ChunkSize) {
                member.Grant = {};
                continue;
            }
            ui64 physicalChunks = sample.PhysicalLimit
                ? Sub(sample.PhysicalLimit, sample.FixedBytes) / sample.ChunkSize
                : Max<ui64>();
            ui64 occupied = ui64(sample.Used) + sample.Ready + sample.Creating;
            ui64 cap = sample.Absent;
            cap = Min(cap, Sub(physicalChunks, occupied));
            cap = Min(cap, Sub(Min(sample.BytesFree / sample.ChunkSize, sample.FilesFree), ui64(sample.Pending)));

            ui64 bytesShare = availableBytes * sample.Weight / totalWeight;
            ui64 filesShare = availableFiles * sample.Weight / totalWeight;
            bytesShare = Min(bytesShare, cap * sample.ChunkSize);
            filesShare = Min(filesShare, cap);
            ui32 growth = ui32(Min(bytesShare / sample.ChunkSize, filesShare));
            member.Grant.Growth = growth;
            member.Grant.RawPool = sample.Used + sample.Ready + sample.Creating + growth;
        }
    }
}

} // namespace NKikimr
