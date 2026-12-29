#include "amp/L1/IpNetworks.h"

#include <algorithm>
#include <charconv>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace pp::adp {

namespace {

/** Whether a 16-byte address is IPv4-mapped (::ffff:a.b.c.d). */
bool IsV4Mapped(const std::array<uint8_t, 16>& a) {
  for (size_t i = 0; i < 10; ++i) {
    if (a[i] != 0) {
      return false;
    }
  }
  return a[10] == 0xff && a[11] == 0xff;
}

/** An IPv4-mapped IPv6 address (::ffff:a.b.c.d) as its IPv4 address; any other address as it is. */
IpEndpoint Unmapped(const IpEndpoint& address) {
  if (address.family != IpEndpoint::Family::V6 || !IsV4Mapped(address.addr)) {
    return address;
  }
  const auto& a = address.addr;
  return IpEndpoint::V4(a[12], a[13], a[14], a[15], address.port);
}

bool LeadingBitsMatch(const std::array<uint8_t, 16>& a, const std::array<uint8_t, 16>& b, const unsigned bits) {
  const unsigned whole = bits / 8;
  for (unsigned i = 0; i < whole; ++i) {
    if (a[i] != b[i]) {
      return false;
    }
  }
  const unsigned rest = bits % 8;
  if (rest == 0) {
    return true;
  }
  const auto mask = static_cast<uint8_t>(0xff << (8 - rest));
  return (a[whole] & mask) == (b[whole] & mask);
}

IpPrefix Fixed(const IpEndpoint::Family family, std::array<uint8_t, 16> addr, const uint8_t length) {
  IpPrefix prefix;
  prefix.family = family;
  prefix.addr = addr;
  prefix.length = length;
  return prefix;
}

const std::vector<IpPrefix>& LocalRanges() {
  using F = IpEndpoint::Family;
  static const std::vector<IpPrefix> ranges = {
      Fixed(F::V4, {10}, 8),
      Fixed(F::V4, {172, 16}, 12),
      Fixed(F::V4, {192, 168}, 16),
      Fixed(F::V4, {169, 254}, 16),
      Fixed(F::V4, {127}, 8),
      Fixed(F::V4, {100, 64}, 10),
      Fixed(F::V6, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 128),
      Fixed(F::V6, {0xfe, 0x80}, 10),
      Fixed(F::V6, {0xfc}, 7),
  };
  return ranges;
}

} // namespace

Roe<IpPrefix> ParseIpPrefix(const std::string& cidr) {
  const size_t slash = cidr.find('/');
  if (slash == std::string::npos) {
    return Error("ip network: no prefix length (want address/length)");
  }
  const std::string host = cidr.substr(0, slash);
  const std::string length_text = cidr.substr(slash + 1);
  unsigned length = 0;
  const auto parsed_length = std::from_chars(length_text.data(), length_text.data() + length_text.size(), length);
  if (length_text.empty() || parsed_length.ec != std::errc{} ||
      parsed_length.ptr != length_text.data() + length_text.size()) {
    return Error("ip network: bad prefix length");
  }
  IpPrefix prefix;
  if (host.find(':') != std::string::npos) {
    if (host.find('%') != std::string::npos) {
      return Error("ip network: ipv6 zone id unsupported");
    }
    prefix.family = IpEndpoint::Family::V6;
    if (::inet_pton(AF_INET6, host.c_str(), prefix.addr.data()) != 1) {
      return Error("ip network: bad ipv6 address");
    }
    if (length > 128) {
      return Error("ip network: ipv6 prefix length beyond 128");
    }
    if (length >= 96 && IsV4Mapped(prefix.addr)) { // ::ffff:a.b.c.d/(96+n) is a.b.c.d/n: addresses are unmapped
      if (length == 96) {
        return Error("ip network: ipv4-mapped prefix length 96 holds every ipv4 address");
      }
      prefix.family = IpEndpoint::Family::V4;
      std::copy(prefix.addr.begin() + 12, prefix.addr.end(), prefix.addr.begin());
      std::fill(prefix.addr.begin() + 4, prefix.addr.end(), uint8_t{0});
      length -= 96;
    }
  } else {
    prefix.family = IpEndpoint::Family::V4;
    if (::inet_pton(AF_INET, host.c_str(), prefix.addr.data()) != 1) {
      return Error("ip network: bad ipv4 address");
    }
    if (length > 32) {
      return Error("ip network: ipv4 prefix length beyond 32");
    }
  }
  if (length == 0) {
    return Error("ip network: prefix length 0 holds every address");
  }
  prefix.length = static_cast<uint8_t>(length);
  for (unsigned bit = length; bit < 128; ++bit) { // clear the host bits
    prefix.addr[bit / 8] = static_cast<uint8_t>(prefix.addr[bit / 8] & ~(0x80u >> (bit % 8)));
  }
  return prefix;
}

Roe<std::vector<IpPrefix>> ParseIpPrefixes(const std::vector<std::string>& cidrs) {
  if (cidrs.size() > kMaxAttachedNetworks) {
    return Error("ip network: more than " + std::to_string(kMaxAttachedNetworks) + " networks");
  }
  std::vector<IpPrefix> prefixes;
  prefixes.reserve(cidrs.size());
  for (const std::string& cidr : cidrs) {
    auto prefix = ParseIpPrefix(cidr);
    if (!prefix) {
      return Error(prefix.error().message + ": " + cidr);
    }
    prefixes.push_back(*prefix);
  }
  return prefixes;
}

bool PrefixContains(const IpPrefix& prefix, const IpEndpoint& address) {
  const IpEndpoint unmapped = Unmapped(address);
  if (unmapped.family != prefix.family || prefix.length == 0) {
    return false;
  }
  return LeadingBitsMatch(prefix.addr, unmapped.addr, prefix.length);
}

IpEndpoint::Family EffectiveFamily(const IpEndpoint& address) {
  return Unmapped(address).family;
}

bool IsInLocalRange(const IpEndpoint& address) {
  for (const IpPrefix& range : LocalRanges()) {
    if (PrefixContains(range, address)) {
      return true;
    }
  }
  return false;
}

bool IsOutsideNetworks(const IpEndpoint& address, const std::vector<IpPrefix>& attached) {
  if (IsInLocalRange(address)) {
    return false;
  }
  for (const IpPrefix& network : attached) {
    if (PrefixContains(network, address)) {
      return false;
    }
  }
  return true;
}

} // namespace pp::adp
