// Fuzz target (pp-specs cpp-source-layout CS027): a carrier lane's frames from the far end, read as a carrier-backed
// link reads them (PeerLink::HandleLaneFrame): lane data to CarrierLane::OnData, a lane ack to OnAck. The lane has
// sent four frames of its own first, so an ack has something to acknowledge; each record is one frame, 10 ms apart,
// and what comes due is resent. A lane never hands over a frame twice, nor more than it was given.

#include "support/fuzz_records.h"

#include "amp/link/AmpAdpCarrier.h"
#include "amp/link/CarrierLane.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::amp;
  int64_t now_ms = 1'000'000;
  CarrierLane lane;
  const std::vector<uint8_t> own = {1, 2, 3, 4};
  for (int i = 0; i < 4; ++i) {
    (void)lane.Wrap(own, now_ms);
  }
  std::set<uint32_t> delivered_seqs;
  for (const auto& record : fuzz::SplitRecords(data, size, 64)) {
    const auto kind = AmpAdpCarrier::DecodeKind(record.bytes);
    if (kind && *kind == AmpAdpPayloadKind::LaneAck) {
      if (auto ack = AmpAdpCarrier::DecodeLaneAck(record.bytes)) {
        lane.OnAck(*ack, now_ms);
      }
    } else if (auto lane_data = AmpAdpCarrier::DecodeLaneData(record.bytes)) {
      const auto received = lane.OnData(lane_data->first, lane_data->second);
      if (!received.deliver.empty() && !delivered_seqs.insert(lane_data->first).second) {
        std::abort(); // the same sequence number handed over twice
      }
    }
    now_ms += 10;
    (void)lane.DueResends(now_ms);
  }
  return 0;
}
