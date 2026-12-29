#include "blobstorage_pdisk_fileset_broker_actor.h"
#include "blobstorage_pdisk_fileset_broker.h"

#include <ydb/library/actors/core/actor_bootstrapped.h>
#include <ydb/library/actors/core/hfunc.h>

namespace NKikimr {

class TFileSetSpaceBrokerActor : public NActors::TActorBootstrapped<TFileSetSpaceBrokerActor> {
public:
    void Bootstrap() {
        TFilesystemSpaceBroker::Instance().Refresh();
        Schedule(TDuration::Seconds(1), new NActors::TEvents::TEvWakeup());
        Become(&TThis::StateWork);
    }

    STFUNC(StateWork) {
        switch (ev->GetTypeRewrite()) {
            hFunc(NActors::TEvents::TEvWakeup, HandleWakeup);
            cFunc(NActors::TEvents::TEvPoison::EventType, PassAway);
        }
    }

    void HandleWakeup(const NActors::TEvents::TEvWakeup::TPtr&) {
        TFilesystemSpaceBroker::Instance().Refresh();
        Schedule(TDuration::Seconds(1), new NActors::TEvents::TEvWakeup());
    }
};

NActors::IActor* CreateFileSetSpaceBrokerActor() {
    return new TFileSetSpaceBrokerActor();
}

} // namespace NKikimr
