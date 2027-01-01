#include "amp/L1/BestEffortFeedback.h"

#include <algorithm>
#include <unordered_map>

namespace pp::adp {

namespace {

void PutU16(std::vector<uint8_t>& out, const uint16_t v) {
  out.push_back(static_cast<uint8_t>(v));
  out.push_back(static_cast<uint8_t>(v >> 8));
}

void PutU32(std::vector<uint8_t>& out, const uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  }
}

uint32_t GetU32(const std::span<const uint8_t> b, const size_t at) {
  return static_cast<uint32_t>(b[at]) | (static_cast<uint32_t>(b[at + 1]) << 8) |
         (static_cast<uint32_t>(b[at + 2]) << 16) | (static_cast<uint32_t>(b[at + 3]) << 24);
}

constexpr size_t kHeaderBytes = 1 + 1 + 2;
constexpr size_t kEntryBytes = 4 + 4;

} // namespace

bool ReceiverReportCodec::LooksLike(const std::span<const uint8_t> wire) {
  return wire.size() >= kHeaderBytes && wire[0] == kReceiverReportLeadingByte;
}

std::vector<uint8_t> ReceiverReportCodec::Encode(const ReceiverReport& report) {
  const size_t count = std::min(report.entries.size(), kMaxReportEntries);
  std::vector<uint8_t> out;
  out.reserve(kHeaderBytes + count * kEntryBytes);
  out.push_back(kReceiverReportLeadingByte);
  out.push_back(kReceiverReportVersion);
  PutU16(out, static_cast<uint16_t>(count));
  for (size_t i = report.entries.size() - count; i < report.entries.size(); ++i) {
    PutU32(out, report.entries[i].seq);
    PutU32(out, report.entries[i].arrival_ms);
  }
  return out;
}

Roe<ReceiverReport> ReceiverReportCodec::Decode(const std::span<const uint8_t> wire) {
  if (!LooksLike(wire)) {
    return Error("amp receiver report: not one");
  }
  if (wire[1] != kReceiverReportVersion) {
    return Error("amp receiver report: unknown version"); // a later one: its sender knows we offered version 1
  }
  const size_t count = static_cast<size_t>(wire[2]) | (static_cast<size_t>(wire[3]) << 8);
  if (count > kMaxReportEntries || wire.size() < kHeaderBytes + count * kEntryBytes) {
    return Error("amp receiver report: bad count");
  }
  ReceiverReport report;
  report.entries.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const size_t at = kHeaderBytes + i * kEntryBytes;
    report.entries.push_back(ReportEntry{GetU32(wire, at), GetU32(wire, at + 4)});
  }
  return report; // bytes past the entries: a later version's appended fields, ignored
}

void BestEffortFeedback::NoteSent(const uint32_t seq, const int64_t now_ms, const size_t bytes) {
  sent_.push_back(Sent{seq, now_ms, bytes});
  while (sent_.size() > kMaxSentKept) {
    sent_.pop_front();
  }
}

void BestEffortFeedback::NoteArrival(const uint32_t seq, const int64_t now_ms) {
  arrivals_.push_back(ReportEntry{seq, static_cast<uint32_t>(now_ms)});
  while (arrivals_.size() > kMaxReportEntries) {
    arrivals_.pop_front();
  }
}

std::optional<ReceiverReport> BestEffortFeedback::TakeReport() {
  if (arrivals_.empty()) {
    return std::nullopt;
  }
  ReceiverReport report;
  report.entries.assign(arrivals_.begin(), arrivals_.end());
  arrivals_.clear();
  return report;
}

ReportFeedback BestEffortFeedback::OnReport(const ReceiverReport& report) {
  ReportFeedback feedback;
  if (report.entries.empty() || sent_.empty()) {
    return feedback;
  }
  std::unordered_map<uint32_t, const Sent*> by_seq;
  by_seq.reserve(sent_.size());
  for (const Sent& s : sent_) {
    by_seq.emplace(s.seq, &s);
  }
  uint32_t lowest = report.entries.front().seq;
  uint32_t highest = lowest;
  std::unordered_map<uint32_t, bool> reported;
  for (const ReportEntry& e : report.entries) {
    lowest = std::min(lowest, e.seq);
    highest = std::max(highest, e.seq);
    if (!reported.emplace(e.seq, true).second) {
      continue; // listed again: one packet is one sample
    }
    if (const auto it = by_seq.find(e.seq); it != by_seq.end()) {
      feedback.samples.push_back(DelaySample{e.seq, it->second->sent_ms, e.arrival_ms, it->second->bytes});
    }
  }
  for (const Sent& s : sent_) {
    if (s.seq > lowest && s.seq < highest && !reported.contains(s.seq)) {
      ++feedback.lost;
    }
  }
  // What the report covered is settled: forget it (later reports cover later packets).
  while (!sent_.empty() && sent_.front().seq <= highest) {
    sent_.pop_front();
  }
  return feedback;
}

} // namespace pp::adp
