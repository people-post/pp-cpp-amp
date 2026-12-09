#include "amp/link/AmpDriver.h"
#include "amp/link/MeshRuntime.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <future>
#include <memory>
#include <thread>

// AmpDriver (docs/HOST_API.md, "One driver"): a runtime's one driver as a thread, as pp-cpp-mesh's pump was.

namespace pbr::test {
namespace {

using namespace std::chrono_literals;

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

TEST(AmpDriverTest, TheDriverIsTheRuntimesOnlyDriverUntilItStops) {
  auto h = Harness();
  pp::amp::AmpDriver driver(*h->runtime_a);
  driver.Start();
  ASSERT_TRUE(driver.IsRunning());

  auto on_driver = std::make_shared<std::promise<std::thread::id>>();
  auto ran = on_driver->get_future();
  h->runtime_a->PostToIo([on_driver]() { on_driver->set_value(std::this_thread::get_id()); });
  ASSERT_EQ(ran.wait_for(5s), std::future_status::ready) << "posted work runs without anyone else driving";
  EXPECT_NE(ran.get(), std::this_thread::get_id()) << "on the driver's thread";

  const uint64_t refused = h->runtime_a->RefusedDrives();
  (void)h->runtime_a->Drive(); // a second driver
  EXPECT_EQ(h->runtime_a->RefusedDrives(), refused + 1);

  driver.Stop();
  EXPECT_FALSE(driver.IsRunning());
  (void)h->runtime_a->Drive(); // released: the host may drive by hand again
  EXPECT_EQ(h->runtime_a->RefusedDrives(), refused + 1);
}

TEST(AmpDriverTest, TwoDriversConnectTwoNodes) {
  auto h = Harness();
  pp::amp::AmpDriver driver_a(*h->runtime_a);
  pp::amp::AmpDriver driver_b(*h->runtime_b);
  driver_a.Start();
  driver_b.Start();

  auto connected = std::make_shared<std::promise<bool>>();
  auto done = connected->get_future();
  h->runtime_a->PostToIo([&h, connected]() {
    (void)h->runtime_a->RegisterEndpoint("b", h->ma_b);
    h->runtime_a->EnsureAssociation("b", [connected](pp::amp::LinkRoe r) { connected->set_value(r.isOk()); });
  });
  ASSERT_EQ(done.wait_for(20s), std::future_status::ready);
  EXPECT_TRUE(done.get());
  EXPECT_EQ(h->runtime_a->CountLinks(), 1u);

  driver_a.Stop();
  driver_b.Stop();
}

TEST(AmpDriverTest, StartAndStopAreIdempotent) {
  auto h = Harness();
  pp::amp::AmpDriver driver(*h->runtime_a);
  driver.Stop();
  driver.Start();
  driver.Start();
  EXPECT_TRUE(driver.IsRunning());
  driver.Stop();
  driver.Stop();
  EXPECT_FALSE(driver.IsRunning());
}

} // namespace
} // namespace pbr::test
