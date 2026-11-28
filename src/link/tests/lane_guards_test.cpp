#include "amp/link/IoLaneMutex.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>

// The two rules that keep the io lane safe (pp-browser #816), as hooks a host can turn on: a lock probe that tells the
// host when a thread takes the io lock where the host forbids it, and a report of any drive turn that ran long.

namespace pbr::test {
namespace {

using pp::amp::IoLaneMutex;
using pp::amp::MeshRuntime;
using std::chrono::milliseconds;

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

thread_local bool t_forbidden = false;
std::atomic<int> g_reports{0};

bool ForbiddenOnThisThread() {
  return t_forbidden;
}
void CountReport() {
  g_reports.fetch_add(1);
}

struct ProbeInstalled {
  ProbeInstalled() {
    g_reports.store(0);
    IoLaneMutex::SetLockProbe(&ForbiddenOnThisThread, &CountReport);
  }
  ~ProbeInstalled() { IoLaneMutex::SetLockProbe(nullptr, nullptr); }
};

TEST(LaneGuardsTest, TheLockProbeReportsALockWhereTheHostForbidsIt) {
  ProbeInstalled installed;
  IoLaneMutex mu;
  mu.lock();
  mu.unlock();
  EXPECT_EQ(g_reports.load(), 0) << "allowed here: nothing told";
  t_forbidden = true;
  mu.lock();
  EXPECT_EQ(g_reports.load(), 1) << "told before the lock is taken";
  EXPECT_TRUE(mu.HeldByThisThread()) << "and the lock is still taken (the host decides whether to stop)";
  mu.unlock();
  EXPECT_TRUE(mu.try_lock());
  mu.unlock();
  EXPECT_EQ(g_reports.load(), 2) << "try_lock asks too";
  t_forbidden = false;
}

TEST(LaneGuardsTest, TheRuntimesLockAndLinkCallsGoThroughTheProbe) {
  auto h = Harness();
  ProbeInstalled installed;
  t_forbidden = true;
  (void)h->runtime_a->IsConnected("nobody"); // a link call: it takes the io lock
  t_forbidden = false;
  EXPECT_GE(g_reports.load(), 1);
  const int before = g_reports.load();
  t_forbidden = true;
  h->runtime_a->PostToIo([] {}); // posting from off the lane takes no io lock (v6.2.0)
  t_forbidden = false;
  EXPECT_EQ(g_reports.load(), before) << "a post is never reported";
}

TEST(LaneGuardsTest, NoProbeNoReport) {
  IoLaneMutex::SetLockProbe(nullptr, nullptr);
  g_reports.store(0);
  t_forbidden = true;
  IoLaneMutex mu;
  mu.lock();
  mu.unlock();
  t_forbidden = false;
  EXPECT_EQ(g_reports.load(), 0);
}

TEST(LaneGuardsTest, ASlowTurnIsReportedWithItsSlowestPartAndWhereItWasWritten) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  std::optional<MeshRuntime::SlowTurn> told;
  int reports = 0;
  rt.SetSlowTurnReporter(milliseconds(30), [&](const MeshRuntime::SlowTurn& turn) {
    ++reports;
    told = turn;
  });
  rt.PostToIo([] { std::this_thread::sleep_for(milliseconds(100)); }); // a lane task that blocks
  (void)rt.Drive();
  ASSERT_EQ(reports, 1);
  ASSERT_TRUE(told.has_value());
  EXPECT_GE(told->total.count(), 90);
  EXPECT_GE(told->slowest.count(), 90);
  EXPECT_STREQ(told->slowest_part, "posted task");
  EXPECT_NE(told->slowest_what.find("TestBody"), std::string::npos)
      << "names the lambda's enclosing function: " << told->slowest_what;

  rt.PostToIo([] {});
  (void)rt.Drive();
  EXPECT_EQ(reports, 1) << "a short turn is not reported";
}

TEST(LaneGuardsTest, ASlowTimerAndTheThresholdAreHonouredAndUnsetMeansNothingIsTimed) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  std::optional<MeshRuntime::SlowTurn> told;
  rt.SetSlowTurnReporter(milliseconds(20), [&](const MeshRuntime::SlowTurn& turn) { told = turn; });
  rt.PostAfter(milliseconds(0), [] { std::this_thread::sleep_for(milliseconds(40)); });
  (void)rt.Drive();
  ASSERT_TRUE(told.has_value());
  EXPECT_STREQ(told->slowest_part, "timer");

  told.reset();
  rt.SetSlowTurnReporter(milliseconds(500), [&](const MeshRuntime::SlowTurn& turn) { told = turn; });
  rt.PostToIo([] { std::this_thread::sleep_for(milliseconds(40)); });
  (void)rt.Drive();
  EXPECT_FALSE(told.has_value()) << "under the threshold";

  rt.SetSlowTurnReporter(milliseconds(0), nullptr);
  rt.PostToIo([] { std::this_thread::sleep_for(milliseconds(40)); });
  (void)rt.Drive();
  EXPECT_FALSE(told.has_value()) << "no reporter: nothing timed, nothing told";
}

} // namespace
} // namespace pbr::test
