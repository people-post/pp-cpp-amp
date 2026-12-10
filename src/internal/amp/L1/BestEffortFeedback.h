// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md).
#pragma once

#include "common/Error.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

namespace pp::adp {

/**
 * A receiver report (pp-specs traffic-classes TC006, phase 2): when best-effort packets arrived, as the receiver saw
 * them, so the sender learns the path's delay and loss on streams nothing acknowledges. Sent on channel 0 to a peer that
 * offers kReceiverReportsFeature; a peer that does not never gets one.
 *
 * Wire (channel 0, leading byte kReceiverReportLeadingByte): [0x05][version 1][count u16 LE] then `count` ×
 * [seq u32 LE][arrival_ms u32 LE]. Arrival times are the receiver's clock (ms, mod 2^32): the sender uses only their
 * differences. Entries in arrival order; at most kMaxReportEntries.
 */
inline constexpr uint8_t kReceiverReportLeadingByte = 5;
inline constexpr uint8_t kReceiverReportVersion = 1;
inline constexpr size_t kMaxReportEntries = 256;
/** The capability-offer feature a peer that reads receiver reports names. */
inline constexpr const char* kReceiverReportsFeature = "amp-receiver-reports/1";

struct ReportEntry {
  uint32_t seq = 0;
  uint32_t arrival_ms = 0;
  bool operator==(const ReportEntry&) const = default;
};

struct ReceiverReport {
  std::vector<ReportEntry> entries;
};

class ReceiverReportCodec {
public:
  static bool LooksLike(std::span<const uint8_t> wire);
  static std::vector<uint8_t> Encode(const ReceiverReport& report);
  static Roe<ReceiverReport> Decode(std::span<const uint8_t> wire);
};

/** One best-effort packet both ends saw: when it left (sender's clock) and arrived (receiver's), its size. */
struct DelaySample {
  uint32_t seq = 0;
  int64_t sent_ms = 0;
  uint32_t arrival_ms = 0;
  size_t bytes = 0;
};

/** What a report told the sender. */
struct ReportFeedback {
  std::vector<DelaySample> samples;
  /** Packets sent between the report's first and last seq that it does not list: lost (or still to come, reordered). */
  uint64_t lost = 0;
};

/**
 * Both ends of receiver reports for one association: as a sender it remembers its recent best-effort packets (seq,
 * when, size) and turns a peer's report into samples and losses; as a receiver it notes arrivals and makes the next
 * report. Owns those two logs only. Io-thread affine, like its Connection.
 */
class BestEffortFeedback {
public:
  /** Sent packets remembered; arrivals kept for the next report (older ones go first). */
  static constexpr size_t kMaxSentKept = 1024;

  void NoteSent(uint32_t seq, int64_t now_ms, size_t bytes);
  void NoteArrival(uint32_t seq, int64_t now_ms);
  /** Whether arrivals wait to be reported. */
  bool HasArrivals() const { return !arrivals_.empty(); }
  /** The report of the arrivals since the last one (the latest kMaxReportEntries), and forget them. */
  std::optional<ReceiverReport> TakeReport();
  /** A peer's report on our packets. */
  ReportFeedback OnReport(const ReceiverReport& report);

private:
  struct Sent {
    uint32_t seq = 0;
    int64_t sent_ms = 0;
    size_t bytes = 0;
  };
  std::deque<Sent> sent_;
  std::deque<ReportEntry> arrivals_;
};

} // namespace pp::adp
