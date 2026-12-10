#include "amp/testing/LinkFaults.h"

#include "amp/L1/Connection.h"
#include "amp/L3/ChannelMux.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/PeerLink.h"
#include "amp/link/RuntimeAccess.h"

namespace pp::amp::testing {

bool LoseAssociation(AmpRuntime& runtime, const LinkHandle link, const AssociationLoss how) {
  return runtime.WithIoLock([&] {
    bool lost = false;
    (void)RuntimeAccess::Core(runtime).WithLiveLink(link, [&](PeerLink& live) {
      adp::Connection* connection = live.IsCarrierBacked() ? nullptr : live.ConnectionOrNull();
      if (!connection || connection->IsClosed()) {
        return;
      }
      if (how == AssociationLoss::Silent) {
        connection->Abandon();
      } else {
        connection->Close();
      }
      lost = true;
    });
    return lost;
  });
}

Roe<void> CloseChannelFromBelow(AmpRuntime& runtime, const LinkHandle link, const uint32_t channel_id) {
  return runtime.WithIoLock([&]() -> Roe<void> {
    Roe<void> result = Error("amp testing: no such link");
    (void)RuntimeAccess::Core(runtime).WithLiveLink(link, [&](PeerLink& live) {
      ChannelMux* mux = live.Mux();
      result = mux ? mux->CloseChannel(channel_id) : Roe<void>(Error("amp testing: the link has no mux"));
    });
    return result;
  });
}

} // namespace pp::amp::testing
