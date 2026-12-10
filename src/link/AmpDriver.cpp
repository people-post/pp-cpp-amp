#include "amp/link/AmpDriver.h"

#include "amp/L1/Endpoint.h"
#include "amp/L1/Types.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/DriverThread.h"
#include "amp/link/RuntimeAccess.h"

namespace pp::amp {

static_assert(AmpDriver::kMaxIdleWait == DriverThread::kMaxIdleWait);

namespace {

DriverThread::Turn DriveTurn(AmpRuntime& runtime) {
  const DriveResult drive = runtime.Drive();
  DriverThread::Turn turn;
  turn.received = drive.received;
  turn.worked = drive.worked;
  turn.more = drive.received >= adp::kDefaultPumpBudget;
  turn.next_due = drive.next_due;
  return turn;
}

} // namespace

AmpDriver::AmpDriver(AmpRuntime& runtime) : runtime_(runtime), thread_(std::make_unique<DriverThread>()) {}

AmpDriver::~AmpDriver() {
  Stop();
}

void AmpDriver::Start(const std::chrono::milliseconds max_wait) {
  if (thread_->IsRunning()) {
    return;
  }
  // Idle, the driver waits on the socket outside the runtime's lock until the runtime's next deadline; work another
  // thread puts on the lane that is due sooner wakes it (the wake handler).
  adp::Endpoint& endpoint = RuntimeAccess::Endpoint(runtime_);
  thread_->SetIdleWait([&endpoint](const std::chrono::milliseconds most) { return endpoint.WaitReadable(most); },
                       [&endpoint]() { endpoint.WakeIdleWait(); });
  runtime_.SetWakeHandler([this]() { thread_->Wake(); });
  thread_->Start([this]() { return DriveTurn(runtime_); }, max_wait, [this]() { runtime_.ClaimDriver(); },
                 [this]() { runtime_.ReleaseDriver(); });
}

void AmpDriver::Stop() {
  if (!thread_->IsRunning()) {
    return;
  }
  thread_->Stop();
  runtime_.SetWakeHandler(nullptr);
}

bool AmpDriver::IsRunning() const {
  return thread_->IsRunning();
}

double AmpDriver::BusyFraction() const {
  return thread_->BusyFraction();
}

uint64_t AmpDriver::SpinGuards() const {
  return thread_->SpinGuards();
}

} // namespace pp::amp
