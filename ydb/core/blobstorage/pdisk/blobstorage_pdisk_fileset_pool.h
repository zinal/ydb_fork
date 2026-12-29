#pragma once

#include "blobstorage_pdisk_allocation.h"

#include <ydb/library/actors/core/actorid.h>

#include <util/datetime/base.h>
#include <util/generic/vector.h>

namespace NKikimr {

ui32 FileSetPoolStep(ui32 pool);
ui32 DampFileSetPool(ui32 current, ui32 raw, ui32 occupied);

struct TFileSetWaitingReservation {
    ui64 Id = 0;
    NActors::TActorId Sender;
    ui64 Cookie = 0;
    ui32 Owner = 0;
    ui32 OwnerRound = 0;
    ui32 Count = 0;
    bool ForHousekeeping = false;
    int RefuseAtColor = 5;
    NPDisk::EAllocationPurpose Purpose = NPDisk::EAllocationPurpose::Recovery;
    TInstant Deadline;
    bool Charged = false;
};

class TFileSetWaitingQueue {
public:
    ui64 Push(TFileSetWaitingReservation item);
    TFileSetWaitingReservation* Find(ui64 id);
    TVector<TFileSetWaitingReservation> Drain();
    TVector<TFileSetWaitingReservation>& Items() {
        return Queue;
    }
    const TVector<TFileSetWaitingReservation>& Items() const {
        return Queue;
    }
    bool Empty() const {
        return Queue.empty();
    }
    ui32 ChargedChunks() const;
    bool HasBetterOrEqualWaiter(NPDisk::EAllocationPurpose purpose) const;

private:
    ui64 NextId = 1;
    TVector<TFileSetWaitingReservation> Queue;
};

} // namespace NKikimr
