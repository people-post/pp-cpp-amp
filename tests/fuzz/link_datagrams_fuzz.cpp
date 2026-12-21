// Fuzz target (pp-specs cpp-source-layout CS027): the datagrams anyone on the internet can send a host. Each record is
// one datagram, read by the host's socket and handed on as a node does (EndpointPump: the endpoint, then the links):
// the association's acceptance and the pre-session budget, the HMAC, WireCodec's packets, version negotiation, Close
// and keepalive payloads, the reliable layer, and on into the link (PeerLink::HandleAdpPayload): the carrier's MSH
// pieces and the MSH handshake.
//
// The pre-session HMAC key is public (PreSessionPeerKey), so a stranger can tag its own packets: flag bit 0 has the
// target tag the datagram as a stranger would. Bit 1 sends it from a second address. Seeds: a real dialer's
// datagrams (tests/fuzz/make_seeds.cpp).

#include "support/amp_fuzz_host.h"
#include "support/fuzz_records.h"

#include "amp/L1/HmacBinder.h"
#include "amp/link/Types.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp;
  auto host = amp::fuzz::FuzzLinkHost::Make();
  const adp::PeerKey key = amp::PreSessionPeerKey();
  for (const auto& record : amp::fuzz::SplitRecords(data, size)) {
    std::vector<uint8_t> datagram(record.bytes.begin(), record.bytes.end());
    if ((record.flags & 1) != 0 && datagram.size() >= adp::kHmacBytes) {
      const auto mac_input = std::span<const uint8_t>(datagram).first(datagram.size() - adp::kHmacBytes);
      const auto tag = adp::HmacBinder::ComputeTag(key, mac_input);
      std::memcpy(datagram.data() + mac_input.size(), tag.data(), tag.size());
    }
    host->Deliver((record.flags & 2) != 0, datagram);
  }
  return 0;
}
