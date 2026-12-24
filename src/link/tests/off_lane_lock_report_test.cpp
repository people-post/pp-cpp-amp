#include "amp/link/AmpGuest.h"
#include "amp/link/IoLaneMutex.h"
#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// The off-lane report: a host is told each time a thread that drives no lane takes the io
// lock outside a setup call, with WithIoLock's caller, so it can see what still waits for the lane's turn.

namespace amp_test {
namespace {

using pp::amp::IoLaneMutex;

std::unique_ptr<AmpTestHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

std::mutex g_mu;
std::vector<IoLaneMutex::CallSite> g_sites;
void Record(const IoLaneMutex::CallSite where) {
  std::lock_guard lock(g_mu);
  g_sites.push_back(where);
}

struct ReporterInstalled {
  ReporterInstalled() {
    {
      std::lock_guard lock(g_mu);
      g_sites.clear();
    }
    IoLaneMutex::SetOffLaneReporter(&Record);
  }
  ~ReporterInstalled() { IoLaneMutex::SetOffLaneReporter(nullptr); }
  std::vector<IoLaneMutex::CallSite> Sites() {
    std::lock_guard lock(g_mu);
    return g_sites;
  }
};

TEST(OffLaneLockReportTest, AnOffLaneWithIoLockIsToldWithItsCallerAndAnAmpReadWithout) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ReporterInstalled installed;
  rt.WithIoLock([] {}); // this thread drives no lane
  const auto sites = installed.Sites();
  ASSERT_EQ(sites.size(), 1u);
  ASSERT_NE(sites[0].file, nullptr);
  EXPECT_NE(std::string(sites[0].file).find("off_lane_lock_report_test"), std::string::npos) << sites[0].file;
  EXPECT_GT(sites[0].line, 0u);
  (void)rt.RemoteCapability("nobody"); // a read inside Amp: no caller site to give
  const auto more = installed.Sites();
  ASSERT_EQ(more.size(), 2u);
  EXPECT_EQ(more[1].file, nullptr);
  (void)rt.IsConnected("nobody"); // a link-state read between turns takes the lock without a wait (v7.7.1)
  EXPECT_EQ(installed.Sites().size(), 2u);
  bool ran = false;
  EXPECT_FALSE(rt.Guest().TryRunOnLane([&] { ran = true; })) << "off the lane: not run, no wait";
  EXPECT_FALSE(ran);
  EXPECT_EQ(installed.Sites().size(), 2u) << "and no lock taken";
}

TEST(OffLaneLockReportTest, SetupCallsDriversAndNestedLocksAreNotTold) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ReporterInstalled installed;
  rt.SetTurnBudget(std::chrono::microseconds(0)); // a setup call
  const auto tick = rt.AddIoTick([] {});
  rt.RemoveIoTick(tick);
  rt.RemoveLinkEventListener(rt.AddLinkEventListener([](const pp::amp::LinkEvent&) {})); // waits for the lane
  const pp::amp::AmpGuest guest = rt.Guest();
  guest.RemoveLinkEventListener(guest.AddLinkEventListener([](const pp::amp::LinkEvent&) {}));
  guest.RemoveIoTick(guest.AddIoDueTick([] { return pp::amp::AmpGuest::kIoTickIdle; }));
  rt.CancelTimer(rt.PostAfter(std::chrono::milliseconds(50), [] {})); // arming never locks; the cancel is teardown
  {
    IoLaneMutex::SetupScope setup; // a host's own setup call
    rt.WithIoLock([] {});
  }
  rt.IoExecutor()->RunAndWait([] {}); // a lifecycle edge
  (void)rt.Drive();                   // this thread drives the lane, by hand
  EXPECT_TRUE(installed.Sites().empty());

  rt.WithIoLock([&] { rt.WithIoLock([] {}); }); // one wait: the nested lock is already held
  EXPECT_EQ(installed.Sites().size(), 1u);
}

TEST(OffLaneLockReportTest, ARuntimeMadeAndDestroyedOffTheLaneIsNotTold) {
  ReporterInstalled installed;
  auto h = Harness(); // each runtime's constructor wires its link manager under the io lock
  h.reset();          // and its destructor, and the manager's, take it to tear down
  EXPECT_TRUE(installed.Sites().empty());
}

TEST(OffLaneLockReportTest, TheClaimedDriverIsNotTold) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ReporterInstalled installed;
  std::thread driver([&] {
    rt.ClaimDriver();
    rt.WithIoLock([] {}); // between turns, the driver takes the lock: its own lane
    (void)rt.NextDueIn();
    rt.ReleaseDriver();
  });
  driver.join();
  EXPECT_TRUE(installed.Sites().empty());
}

TEST(OffLaneLockReportTest, NoReporterNothingIsTold) {
  auto h = Harness();
  IoLaneMutex::SetOffLaneReporter(nullptr);
  {
    std::lock_guard lock(g_mu);
    g_sites.clear();
  }
  h->runtime_a->WithIoLock([] {});
  std::lock_guard lock(g_mu);
  EXPECT_TRUE(g_sites.empty());
}

} // namespace
} // namespace amp_test
