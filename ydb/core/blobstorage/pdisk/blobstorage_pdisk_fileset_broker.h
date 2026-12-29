#pragma once

#include <util/generic/hash.h>
#include <util/generic/string.h>
#include <util/system/mutex.h>

namespace NKikimr {

struct TFileSetBrokerSample {
    ui64 BytesFree = 0;
    ui64 FilesFree = 0;
    ui64 ChunkSize = 0;
    ui64 FixedBytes = 0;
    ui64 PhysicalLimit = 0;
    ui32 Used = 0;
    ui32 Ready = 0;
    ui32 Creating = 0;
    ui32 Absent = 0;
    ui32 Pending = 0;
    ui32 Weight = 1;
    bool StatOk = false;
};

struct TFileSetBrokerGrant {
    ui32 Growth = 0;
    ui32 RawPool = 0;
};

class TFilesystemSpaceBroker {
public:
    static TFilesystemSpaceBroker& Instance();

    void Register(ui32 pdiskId, const TString& path, ui64 chunkSize, ui64 fixedBytes, ui64 physicalLimit, ui32 weight);
    void Unregister(ui32 pdiskId);
    void UpdateUsage(ui32 pdiskId, ui32 used, ui32 ready, ui32 creating, ui32 absent, ui32 pending);
    void NoteCreated(ui32 pdiskId, ui32 files);
    TFileSetBrokerGrant GetGrant(ui32 pdiskId);
    void Refresh();

    static ui64 Sub(ui64 a, ui64 b) {
        return a > b ? a - b : 0;
    }

private:
    struct TMember {
        TString Path;
        ui64 Dev = 0;
        TFileSetBrokerSample Sample;
        TFileSetBrokerGrant Grant;
    };

    void RefreshLocked();

    TMutex Mutex;
    THashMap<ui32, TMember> Members;
};

} // namespace NKikimr
