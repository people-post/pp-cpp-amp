#include "amp/L3/Capability.h"

#include "amp/L3/ChannelWire.h"

namespace pp::amp {

namespace {

Roe<void> AppendStringList(std::vector<uint8_t>& out, const std::vector<std::string>& items) {
  if (items.size() > 0xFFFF) {
    return Error("amp cap: too many strings");
  }
  out.push_back(static_cast<uint8_t>(items.size()));
  out.push_back(static_cast<uint8_t>(items.size() >> 8));
  for (const auto& item : items) {
    auto encoded = ChannelWire::EncodeLenUtf8Le(item);
    if (!encoded) {
      return encoded.error();
    }
    out.insert(out.end(), encoded->begin(), encoded->end());
  }
  return Roe<void>();
}

Roe<std::vector<std::string>> ReadStringList(std::span<const uint8_t>& wire) {
  if (wire.size() < 2) {
    return Error("amp cap: truncated string list count");
  }
  const uint16_t count = static_cast<uint16_t>(wire[0]) | (static_cast<uint16_t>(wire[1]) << 8);
  wire = wire.subspan(2);
  std::vector<std::string> out;
  out.reserve(count);
  for (uint16_t i = 0; i < count; ++i) {
    size_t consumed = 0;
    auto s = ChannelWire::DecodeLenUtf8Le(wire, consumed);
    if (!s) {
      return s.error();
    }
    wire = wire.subspan(consumed);
    out.push_back(std::move(*s));
  }
  return out;
}

} // namespace

Roe<std::vector<uint8_t>> CapabilityCodec::Encode(const CapabilityPayload& payload) {
  std::vector<uint8_t> out;
  out.push_back(kCapabilityOfferVersion);
  auto peer = ChannelWire::EncodeLenUtf8Le(payload.local_peer_id);
  if (!peer) {
    return peer.error();
  }
  out.insert(out.end(), peer->begin(), peer->end());
  if (auto addrs = AppendStringList(out, payload.listen_multiaddrs); !addrs) {
    return addrs.error();
  }
  if (auto protocols = AppendStringList(out, payload.protocols); !protocols) {
    return protocols.error();
  }
  out.push_back(payload.amp_wire);
  auto version = ChannelWire::EncodeLenUtf8Le(payload.node_version);
  if (!version) {
    return version.error();
  }
  out.insert(out.end(), version->begin(), version->end());
  if (auto features = AppendStringList(out, payload.features); !features) {
    return features.error();
  }
  if (!payload.amp_features.empty()) {
    if (auto amp = AppendStringList(out, payload.amp_features); !amp) {
      return amp.error();
    }
  }
  return out;
}

Roe<CapabilityPayload> CapabilityCodec::Decode(std::span<const uint8_t> wire) {
  if (wire.empty() || wire[0] != kCapabilityOfferVersion) {
    return Error("amp cap: bad version");
  }
  auto span = wire.subspan(1);
  size_t consumed = 0;
  auto peer = ChannelWire::DecodeLenUtf8Le(span, consumed);
  if (!peer) {
    return peer.error();
  }
  span = span.subspan(consumed);
  auto addrs = ReadStringList(span);
  if (!addrs) {
    return addrs.error();
  }
  auto protocols = ReadStringList(span);
  if (!protocols) {
    return protocols.error();
  }
  if (span.empty()) {
    return Error("amp cap: missing wire version");
  }
  CapabilityPayload out;
  out.amp_wire = span[0];
  span = span.subspan(1);
  auto version = ChannelWire::DecodeLenUtf8Le(span, consumed);
  if (!version) {
    return version.error();
  }
  span = span.subspan(consumed);
  auto features = ReadStringList(span);
  if (!features) {
    return features.error();
  }
  out.local_peer_id = std::move(*peer);
  out.listen_multiaddrs = std::move(*addrs);
  out.protocols = std::move(*protocols);
  out.node_version = std::move(*version);
  out.features = std::move(*features);
  if (!span.empty()) {
    // Amp's features (v8.2). Bytes that are no such list are some other release's: none, as an offer without them.
    if (auto amp = ReadStringList(span)) {
      out.amp_features = std::move(*amp);
    }
  }
  return out; // bytes past these are a later version's fields
}

} // namespace pp::amp
