// Fuzz target (pp-specs cpp-source-layout CS027): the frames a stranger sends through a circuit relay. A relay hands
// over a far peer's carrier frames before any handshake, so a link nested in a carrier reads them as they come
// (PeerLink::HandleCarrierFrame): lane frames, an MSH message whole or in pieces (PushMshChunk), and the handshake.
// Each record is one frame; 10 ms pass between frames. The carrier here belongs to no mux, so what the link answers
// goes nowhere, as when the relay's channel has closed. Seeds: the carrier_payload seeds and a real handshake.

#include "support/amp_fuzz_host.h"
#include "support/fuzz_records.h"

#include "amp/L3/ChannelSession.h"
#include "amp/link/PeerLink.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::amp;
  fuzz::FuzzResetRandom();
  int64_t now_ms = 1'000'000;
  PeerLinkHostPorts host;
  host.now_ms = [&now_ms] { return now_ms; };
  host.derive_peer_id = [](const ByteVector&) { return std::string("QmFuzzFarPeer"); };
  host.on_established = [](PeerLink&) { return true; };
  host.schedule_drop = [](LinkHandle) {};
  host.schedule_drop_closed = [](LinkHandle) {};
  host.schedule_adopt_alias = [](std::string, std::string, TransportClass) {};
  host.has_other_connected = [](const std::string&, TransportClass) { return false; };
  auto carrier = std::make_shared<ChannelSession>();
  auto link = std::make_unique<PeerLink>("far-peer", "", false, carrier, fuzz::FuzzIdentity(1), std::move(host));
  link->StartInboundHandshake([](PeerLink::LinkRoe) {});
  for (const auto& record : fuzz::SplitRecords(data, size)) {
    link->HandleFirstCarrierFrame(record.bytes);
    now_ms += 10;
  }
  return 0;
}
