#include "amp/L1/BestEffortFeedback.h"

#include <gtest/gtest.h>

// Receiver reports (pp-specs traffic-classes phase 2): the receiver says when best-effort packets arrived; the sender
// turns that into delay samples and losses.

namespace pp::adp {
namespace {

TEST(ReceiverReportCodecTest, RoundTripsAndToleratesLaterFields) {
  ReceiverReport report;
  report.entries = {{7, 1'000}, {8, 1'004}, {10, 1'030}};
  auto wire = ReceiverReportCodec::Encode(report);
  EXPECT_EQ(wire[0], kReceiverReportLeadingByte);
  EXPECT_EQ(wire.size(), 4u + 3u * 8u);
  ASSERT_TRUE(ReceiverReportCodec::LooksLike(wire));
  auto decoded = ReceiverReportCodec::Decode(wire);
  ASSERT_TRUE(decoded.isOk()) << decoded.error().message;
  EXPECT_EQ(decoded->entries, report.entries);
  wire.push_back(0xAB); // a later version's appended field
  ASSERT_TRUE(ReceiverReportCodec::Decode(wire).isOk());
}

TEST(ReceiverReportCodecTest, ShortUnknownOrOtherMessagesAreRefused) {
  ReceiverReport report;
  report.entries = {{1, 2}};
  auto wire = ReceiverReportCodec::Encode(report);
  auto cut = wire;
  cut.pop_back();
  EXPECT_FALSE(ReceiverReportCodec::Decode(cut).isOk());
  auto later = wire;
  later[1] = kReceiverReportVersion + 1;
  EXPECT_FALSE(ReceiverReportCodec::Decode(later).isOk()) << "a version this side never offered";
  const std::vector<uint8_t> offer = {4, 0, 0, 0};
  EXPECT_FALSE(ReceiverReportCodec::LooksLike(offer)) << "the capability offer is not a report";
}

TEST(ReceiverReportCodecTest, AtMostTheLatestEntriesAreEncoded) {
  ReceiverReport report;
  for (uint32_t i = 0; i < kMaxReportEntries + 10; ++i) {
    report.entries.push_back({i, i});
  }
  auto decoded = ReceiverReportCodec::Decode(ReceiverReportCodec::Encode(report));
  ASSERT_TRUE(decoded.isOk());
  ASSERT_EQ(decoded->entries.size(), kMaxReportEntries);
  EXPECT_EQ(decoded->entries.front().seq, 10u);
}

TEST(BestEffortFeedbackTest, ArrivalsMakeOneReportThenNone) {
  BestEffortFeedback receiver;
  EXPECT_FALSE(receiver.TakeReport().has_value());
  receiver.NoteArrival(1, 100);
  receiver.NoteArrival(2, 105);
  EXPECT_TRUE(receiver.HasArrivals());
  auto report = receiver.TakeReport();
  ASSERT_TRUE(report.has_value());
  EXPECT_EQ(report->entries, (std::vector<ReportEntry>{{1, 100}, {2, 105}}));
  EXPECT_FALSE(receiver.HasArrivals());
  EXPECT_FALSE(receiver.TakeReport().has_value());
}

TEST(BestEffortFeedbackTest, AReportGivesSamplesAndLosses) {
  BestEffortFeedback sender;
  for (uint32_t seq = 1; seq <= 6; ++seq) {
    sender.NoteSent(seq, 1'000 + seq * 10, 100 + seq);
  }
  ReceiverReport report;
  report.entries = {{1, 50'020}, {2, 50'031}, {4, 50'060}, {5, 50'075}}; // 3 lost; 6 not yet reported
  const ReportFeedback feedback = sender.OnReport(report);
  ASSERT_EQ(feedback.samples.size(), 4u);
  EXPECT_EQ(feedback.samples[2].seq, 4u);
  EXPECT_EQ(feedback.samples[2].sent_ms, 1'040);
  EXPECT_EQ(feedback.samples[2].arrival_ms, 50'060u);
  EXPECT_EQ(feedback.samples[2].bytes, 104u);
  EXPECT_EQ(feedback.lost, 1u) << "3, between the first and last reported; 6 is past the report";
  ReceiverReport later;
  later.entries = {{6, 50'090}};
  const ReportFeedback next = sender.OnReport(later);
  ASSERT_EQ(next.samples.size(), 1u) << "what the first report covered is settled; 6 still matches";
  EXPECT_EQ(next.lost, 0u);
}

// A packet listed more than once in a report is one sample: samples never outnumber the packets sent.
TEST(BestEffortFeedbackTest, APacketListedOverAndOverIsOneSample) {
  BestEffortFeedback sender;
  sender.NoteSent(1, 1'000, 500);
  sender.NoteSent(2, 1'010, 500);
  ReceiverReport report;
  for (size_t i = 0; i + 1 < kMaxReportEntries; ++i) {
    report.entries.push_back(ReportEntry{1, 5'000});
  }
  report.entries.push_back(ReportEntry{2, 5'010});
  const ReportFeedback feedback = sender.OnReport(report);
  ASSERT_EQ(feedback.samples.size(), 2u);
  EXPECT_EQ(feedback.samples[0].seq, 1u);
  EXPECT_EQ(feedback.samples[1].seq, 2u);
  EXPECT_EQ(feedback.lost, 0u);
}

TEST(BestEffortFeedbackTest, LogsAreBounded) {
  BestEffortFeedback f;
  for (uint32_t seq = 0; seq < BestEffortFeedback::kMaxSentKept + 100; ++seq) {
    f.NoteSent(seq, seq, 1);
    f.NoteArrival(seq, seq);
  }
  auto report = f.TakeReport();
  ASSERT_TRUE(report.has_value());
  EXPECT_EQ(report->entries.size(), kMaxReportEntries);
  ReceiverReport stale;
  stale.entries = {{5, 5}};
  EXPECT_TRUE(f.OnReport(stale).samples.empty()) << "long forgotten";
}

} // namespace
} // namespace pp::adp
