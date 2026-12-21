// Fuzz target (pp-specs cpp-source-layout CS027): channel frames from a peer, which anyone becomes once the MSH
// handshake is done. Each record is one frame as the session hands it over once opened, to the link's mux
// (ChannelMux::OnFrameInbound): ChannelWire's frames — open, open-ack, data, reset, close — and FRAG pieces joined by
// MessageReassembly. The mux answers as a dialed node's does (a responder, a link's open budget, one protocol served);
// its answers go nowhere. 10 ms pass between frames. First each frame is checked alone: what ChannelWire decodes
// encodes again and decodes to the same frame.

#include "support/fuzz_records.h"

#include "amp/L3/ChannelMux.h"
#include "amp/L3/ChannelWire.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace {

using pp::amp::ChannelFrame;
using pp::amp::ChannelWire;

void Check(bool ok) {
  if (!ok) {
    std::abort();
  }
}

bool SameFrame(const ChannelFrame& a, const ChannelFrame& b) {
  return a.header.frame_type == b.header.frame_type && a.header.channel_id == b.header.channel_id &&
         a.header.channel_seq == b.header.channel_seq && a.payload == b.payload &&
         a.open.protocol_id == b.open.protocol_id && a.open.channel_class == b.open.channel_class &&
         a.open.flags == b.open.flags && a.open.max_message_bytes == b.open.max_message_bytes &&
         a.open_ack_result == b.open_ack_result && a.reset_code == b.reset_code && a.frag.msg_id == b.frag.msg_id &&
         a.frag.frag_index == b.frag.frag_index && a.frag.frag_count == b.frag.frag_count &&
         a.frag.total_len == b.frag.total_len && a.frag.chunk == b.frag.chunk;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::amp;
  int64_t now_ms = 1'000'000;
  auto mux = std::make_unique<ChannelMux>(false);
  mux->SetTransport([](pp::adp::QosClass, std::vector<uint8_t>) { return pp::Roe<void>(); });
  mux->SetClock([&now_ms] { return now_ms; });
  mux->SetOpenBudget(OpenBudget{.per_window = 64, .window_ms = 1000}); // a link's default (PeerLinkBudgets)
  mux->SetRefuseUnhandledOpens(true);
  ChannelMux* raw = mux.get();
  mux->SetProtocolHandler("/fuzz/echo/1.0.0", [raw](uint32_t channel_id, const std::string&) {
    raw->SetDataHandler(
        channel_id, [raw](uint32_t id, std::vector<uint8_t> payload) { (void)raw->SendData(id, std::move(payload)); });
  });
  for (const auto& record : fuzz::SplitRecords(data, size, 64)) {
    if (auto frame = ChannelWire::Decode(record.bytes)) {
      auto encoded = ChannelWire::Encode(*frame);
      if (encoded) { // a decoded frame of a kind this side only reads may have no encoding
        auto again = ChannelWire::Decode(*encoded);
        Check(again.isOk() && SameFrame(*again, *frame));
      }
    }
    (void)mux->OnFrameInbound(record.bytes);
    now_ms += 10;
  }
  return 0;
}
