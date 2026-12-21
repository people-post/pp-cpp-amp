// Fuzz target (pp-specs cpp-source-layout CS027): a multiaddr's text from outside — a peer's capability offer, a DHT
// record, a directory row, a punch candidate, a dial-back target. Parsed as every caller parses it
// (ParseAdpMultiaddr; PeerIdFromMultiaddr). An address with an IP formats back to text that parses to the same
// endpoint and PeerId.

#include "amp/link/AdpMultiaddr.h"
#include "amp/link/PeerId.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::amp;
  const std::string_view text(reinterpret_cast<const char*>(data), size);
  (void)PeerIdFromMultiaddr(text);
  auto parsed = ParseAdpMultiaddr(text);
  if (!parsed || parsed->IsHostname()) {
    return 0;
  }
  auto formatted = FormatAdpMultiaddr(parsed->endpoint, parsed->peer_id);
  if (!formatted) {
    return 0; // a PeerId this side would not write
  }
  auto again = ParseAdpMultiaddr(*formatted);
  if (!again || !(again->endpoint == parsed->endpoint) || again->peer_id != parsed->peer_id) {
    std::abort();
  }
  return 0;
}
