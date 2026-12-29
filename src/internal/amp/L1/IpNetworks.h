// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpRuntime::SetAttachedNetworks instead.
#pragma once

#include "amp/L1/Types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pp::adp {

/** An IP network: an address and how many of its leading bits name the network ("203.0.113.0/24"). */
struct IpPrefix {
  IpEndpoint::Family family = IpEndpoint::Family::V4;
  /** The network's address, in the first 4 bytes for IPv4; bits past `length` are zero. */
  std::array<uint8_t, 16> addr{};
  /** 1..32 for IPv4, 1..128 for IPv6: a prefix of 0 would hold every address, and is refused. */
  uint8_t length = 0;

  bool operator==(const IpPrefix& o) const = default;
};

/** At most this many networks a host is attached to (AmpRuntime::SetAttachedNetworks). */
inline constexpr size_t kMaxAttachedNetworks = 64;

/**
 * "203.0.113.0/24" or "2001:db8::/64". Refused: no "/", an address that does not parse (an IPv6 zone id too), a length
 * that is not a number, is 0, or is beyond 32 (IPv4) or 128 (IPv6). Bits past the length are cleared. An IPv4-mapped
 * prefix of 97 to 128 is its IPv4 prefix (::ffff:a.b.c.d/(96+n) is a.b.c.d/n; 96 is refused like 0): addresses are
 * judged unmapped.
 */
Roe<IpPrefix> ParseIpPrefix(const std::string& cidr);

/**
 * Every entry of `cidrs` parsed (ParseIpPrefix), or the first refusal: the list is taken whole or not at all. More than
 * kMaxAttachedNetworks entries are refused too.
 */
Roe<std::vector<IpPrefix>> ParseIpPrefixes(const std::vector<std::string>& cidrs);

/** `address` is inside `prefix` (an IPv4-mapped IPv6 address is read as its IPv4 address). The port is not read. */
bool PrefixContains(const IpPrefix& prefix, const IpEndpoint& address);

/**
 * `address` is in a range that is never past this host's local networks, whatever they are: IPv4 10/8, 172.16/12,
 * 192.168/16, 169.254/16, 127/8 and the shared address space 100.64/10; IPv6 ::1, fe80::/10 and fc00::/7. An
 * IPv4-mapped IPv6 address is read as its IPv4 address.
 */
bool IsInLocalRange(const IpEndpoint& address);

/** An IPv4-mapped IPv6 address (::ffff:a.b.c.d) as its IPv4 address (same port); any other address as it is. */
IpEndpoint Unmapped(const IpEndpoint& address);

/** The family `address` is reached by: IPv4 for an IPv4-mapped IPv6 address (::ffff:a.b.c.d), else its own. */
IpEndpoint::Family EffectiveFamily(const IpEndpoint& address);

/** Neither in a local range (IsInLocalRange) nor inside any of `attached`: a peer reached past this host's networks. */
bool IsOutsideNetworks(const IpEndpoint& address, const std::vector<IpPrefix>& attached);

} // namespace pp::adp
