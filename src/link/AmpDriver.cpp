#include "amp/link/AmpDriver.h"

#include "amp/L1/Types.h"
#include "amp/link/MeshRuntime.h"

namespace pp::amp {

AmpDriver::AmpDriver(MeshRuntime& runtime) : runtime_(runtime) {}

AmpDriver::~AmpDriver() {
  Stop();
}

void AmpDriver::Start(const std::chrono::milliseconds max_wait) {
  if (thread_.IsRunning()) {
    return;
  }
  // Idle, the driver waits on the socket outside the runtime's lock until the runtime's next deadline; work another
  // thread puts on the lane that is due sooner wakes it (the wake handler).
  thread_.SetIdleWait(
      [this](const std::chrono::milliseconds most) { return runtime_.GetEndpoint().WaitReadable(most); },
      [this]() { runtime_.GetEndpoint().WakeIdleWait(); });
  runtime_.SetWakeHandler([this]() { thread_.Wake(); });
  thread_.Start([this]() { return DriveTurn(); }, max_wait, [this]() { runtime_.ClaimDriver(); },
                [this]() { runtime_.ReleaseDriver(); });
}

void AmpDriver::Stop() {
  if (!thread_.IsRunning()) {
    return;
  }
  thread_.Stop();
  runtime_.SetWakeHandler(nullptr);
}

DriverThread::Turn AmpDriver::DriveTurn() {
  const DriveResult drive = runtime_.Drive();
  DriverThread::Turn turn;
  turn.received = drive.received;
  turn.worked = drive.worked;
  turn.more = drive.received >= adp::kDefaultPumpBudget;
  turn.next_due = drive.next_due;
  return turn;
}

} // namespace pp::amp
