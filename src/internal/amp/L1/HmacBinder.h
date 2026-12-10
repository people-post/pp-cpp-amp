// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/Types.h"

#include "crypto/Hmac.h"

#include <array>
#include <span>
#include <vector>

namespace pp::adp {

class HmacBinder {
public:
  explicit HmacBinder(PeerKey key);

  Roe<std::vector<uint8_t>> Seal(std::span<const uint8_t> header_and_payload) const;
  /** Append HMAC in place (avoids an extra body copy when the caller owns the wire buffer). */
  Roe<std::vector<uint8_t>> Seal(std::vector<uint8_t>&& header_and_payload) const;
  Roe<void> Verify(std::span<const uint8_t> datagram) const;

  void SetKey(PeerKey key);
  const PeerKey& Key() const { return key_; }

  static std::array<uint8_t, kHmacBytes> ComputeTag(const PeerKey& key, std::span<const uint8_t> mac_input);

private:
  PeerKey key_;
  /** key_'s HMAC with its pads hashed once (pp-cpp-crypto, BoringSSL). */
  crypto::HmacSha256 mac_;
};

} // namespace pp::adp
