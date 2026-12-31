#include "blobstorage_pdisk_fileset_pool.h"

#include <util/generic/algorithm.h>

namespace NKikimr {

ui32 FileSetPoolStep(ui32 pool) {
    return Max(2u, pool / 50);
}

ui32 DampFileSetPool(ui32 current, ui32 raw, ui32 occupied) {
    const ui32 step = FileSetPoolStep(current ? current : raw);
    if (raw < current) {
        ui32 next = raw - (raw % step);
        return Max(next, occupied);
    }
    if (raw >= current + 2 * step) {
        ui32 next = raw - (raw % step);
        return Max(next, occupied);
    }
    return Max(current, occupied);
}

ui64 TFileSetWaitingQueue::Push(TFileSetWaitingReservation item) {
    item.Id = NextId++;
    Queue.push_back(std::move(item));
    return Queue.back().Id;
}

TFileSetWaitingReservation* TFileSetWaitingQueue::Find(ui64 id) {
    for (auto& item : Queue) {
        if (item.Id == id) {
            return &item;
        }
    }
    return nullptr;
}

TVector<TFileSetWaitingReservation> TFileSetWaitingQueue::Drain() {
    TVector<TFileSetWaitingReservation> items;
    items.swap(Queue);
    return items;
}

ui32 TFileSetWaitingQueue::ChargedChunks() const {
    ui32 charged = 0;
    for (const auto& item : Queue) {
        if (item.Charged) {
            charged += item.Count;
        }
    }
    return charged;
}

bool TFileSetWaitingQueue::HasBetterOrEqualWaiter(NPDisk::EAllocationPurpose purpose) const {
    const ui32 rank = NPDisk::AllocationReserveRank(purpose);
    for (const auto& item : Queue) {
        if (NPDisk::AllocationReserveRank(item.Purpose) <= rank) {
            return true;
        }
    }
    return false;
}

} // namespace NKikimr
