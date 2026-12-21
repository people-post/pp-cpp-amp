// Fuzz target (pp-specs cpp-source-layout CS027): the MSH handshake fed by a stranger — anyone can start one. Each
// record is one MSH message as PeerLink hands it over once its pieces are joined (MshAdpHandshake::HandleMsh): the
// low three flag bits are its type, the bytes its body. The first record's bit 7 makes this end the initiator (it
// sends its hello first and reads the answers), else the responder. As PeerLink does, the handshake gets nothing more
// once it failed or completed. Seeds: the messages of a real handshake (tests/fuzz/make_seeds.cpp).

#include "support/amp_fuzz_host.h"
#include "support/fuzz_records.h"

#include "amp/link/MshAdpHandshake.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::amp;
  fuzz::FuzzResetRandom();
  const auto records = fuzz::SplitRecords(data, size, 8);
  const bool initiator = !records.empty() && (records.front().flags & 0x80) != 0;
  bool done = false;
  auto handshake = std::make_unique<MshAdpHandshake>(
      initiator ? MshAdpHandshake::Role::Initiator : MshAdpHandshake::Role::Responder, fuzz::FuzzIdentity(1),
      [](std::vector<uint8_t>) { return pp::Roe<void>(); }, [&done](pp::Roe<MshAdpEstablished>) { done = true; });
  if (initiator && !handshake->Start()) {
    return 0;
  }
  for (const auto& record : records) {
    if (done || handshake->IsComplete()) {
      break;
    }
    if (!handshake->HandleMsh(static_cast<MshMessageType>(record.flags & 0x07), record.bytes)) {
      break;
    }
  }
  return 0;
}
