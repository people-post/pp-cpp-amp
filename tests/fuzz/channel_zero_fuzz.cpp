// Fuzz target (pp-specs cpp-source-layout CS027): channel 0's messages from a peer, which anyone becomes once the MSH
// handshake is done. Read as PeerLinkManager::OnCh0Data reads them, by their leading bytes: a session control message
// (a rekey), a receiver report, or else the capability offer — whose listen addresses go into the dial book
// (DialBook::IngestRemoteAddrs). What decodes encodes again and decodes to the same value.

#include "amp/L1/BestEffortFeedback.h"
#include "amp/L2/SessionControl.h"
#include "amp/L3/Capability.h"
#include "amp/link/DialBook.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace {

void Check(bool ok) {
  if (!ok) {
    std::abort();
  }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::amp;
  const std::span<const uint8_t> payload(data, size);

  if (SessionControlCodec::LooksLike(payload)) {
    if (auto message = SessionControlCodec::Decode(payload)) {
      auto encoded = SessionControlCodec::Encode(*message);
      Check(encoded.isOk());
      auto again = SessionControlCodec::Decode(*encoded);
      Check(again.isOk() && again->kind == message->kind && again->target_epoch == message->target_epoch);
    }
    return 0;
  }
  if (pp::adp::ReceiverReportCodec::LooksLike(payload)) {
    if (auto report = pp::adp::ReceiverReportCodec::Decode(payload)) {
      auto again = pp::adp::ReceiverReportCodec::Decode(pp::adp::ReceiverReportCodec::Encode(*report));
      Check(again.isOk() && again->entries == report->entries);
    }
    return 0;
  }
  auto offer = CapabilityCodec::Decode(payload);
  if (!offer) {
    return 0;
  }
  auto encoded = CapabilityCodec::Encode(*offer);
  Check(encoded.isOk());
  auto again = CapabilityCodec::Decode(*encoded);
  Check(again.isOk() && again->local_peer_id == offer->local_peer_id &&
        again->listen_multiaddrs == offer->listen_multiaddrs && again->protocols == offer->protocols &&
        again->amp_wire == offer->amp_wire && again->node_version == offer->node_version &&
        again->features == offer->features && again->amp_features == offer->amp_features);
  DialBook book(PeerLinkConfig{});
  book.IngestRemoteAddrs(offer->local_peer_id.empty() ? std::string("QmFuzzPeer") : offer->local_peer_id,
                         offer->listen_multiaddrs);
  return 0;
}
