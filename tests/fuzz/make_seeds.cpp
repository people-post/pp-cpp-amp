// Writes the seeds of Amp's fuzz targets (tests/fuzz/<target>/), from a real dial and handshake and from Amp's own
// encoders. Run it again when a format changes:
//
//   cmake --build <build> --target pp_amp_fuzz_seeds && <build>/tests/fuzz/pp_amp_fuzz_seeds tests/fuzz
//
// A file it writes replaces the one of the same name; kept inputs (crash-*) are never touched.

#include "support/amp_fuzz_host.h"
#include "support/fuzz_records.h"

#include "amp/L1/BestEffortFeedback.h"
#include "amp/L1/WireCodec.h"
#include "amp/L2/MshMessages.h"
#include "amp/L2/SessionControl.h"
#include "amp/L3/Capability.h"
#include "amp/L3/ChannelWire.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpAdpCarrier.h"
#include "amp/link/MshAdpHandshake.h"

#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace pp;
using namespace pp::amp;
using Bytes = std::vector<uint8_t>;
using Records = std::vector<std::pair<uint8_t, Bytes>>;

std::filesystem::path g_root;

void Write(const std::string& target, const std::string& name, const Bytes& bytes) {
  const auto dir = g_root / target;
  std::filesystem::create_directories(dir);
  std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

[[noreturn]] void Fail(const char* what) {
  std::fprintf(stderr, "pp_amp_fuzz_seeds: %s\n", what);
  std::exit(1);
}

/** The datagrams one end sends, recorded on their way to the hub. */
class RecordingIo final : public adp::DatagramIo {
public:
  explicit RecordingIo(std::shared_ptr<adp::DatagramIo> inner) : inner_(std::move(inner)) {}
  Roe<void> SendTo(const adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    sent.emplace_back(datagram.begin(), datagram.end());
    return inner_->SendTo(peer, datagram);
  }
  Roe<std::optional<std::pair<adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    return inner_->RecvFrom();
  }
  adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }
  std::vector<Bytes> sent;

private:
  std::shared_ptr<adp::DatagramIo> inner_;
};

/** A dialer at the stranger's address connects to a fuzz host: what it sent, in order. */
std::vector<Bytes> DialerDatagrams() {
  fuzz::FuzzResetRandom();
  auto hub = adp::MemoryDatagramIo::MakeHub();
  auto host = fuzz::FuzzLinkHost::Make(hub);
  auto recording =
      std::make_shared<RecordingIo>(std::make_shared<adp::MemoryDatagramIo>(hub, fuzz::FuzzStrangerAddress()));
  adp::Endpoint endpoint(recording, host->clock);
  PeerLinkConfig config;
  config.peer_id_from_identity = [host_key = fuzz::FuzzIdentity(1).ml_dsa_public_key](const ByteVector& key) {
    return key == host_key ? std::string("QmFuzzHost") : std::string("QmOther");
  };
  {
    PeerLinkManager links(endpoint, fuzz::FuzzIdentity(0), "QmFuzzDialer", config);
    EndpointPump pump(endpoint, links);
    auto multiaddr = FormatAdpMultiaddr(fuzz::FuzzHostAddress(), "QmFuzzHost");
    if (!multiaddr || !links.RegisterEndpoint("host", *multiaddr)) {
      Fail("cannot register the host");
    }
    bool done = false;
    links.EnsureAssociation("host", [&done](LinkRoe) { done = true; });
    for (int round = 0; round < 400 && !(done && links.IsConnected("host")); ++round) {
      pump.Pump();
      host->pump->Pump();
      pump.Tick();
      host->pump->Tick();
      host->clock->Advance(10);
    }
    if (!links.IsConnected("host")) {
      Fail("the dial did not connect");
    }
    for (int round = 0; round < 20; ++round) { // the exchanges right after (capabilities)
      pump.Pump();
      host->pump->Pump();
      pump.Tick();
      host->pump->Tick();
      host->clock->Advance(10);
    }
  }
  return recording->sent;
}

/** The MSH messages of a real handshake: initiator's (to the responder) and responder's (to the initiator). */
std::pair<Records, Records> HandshakeMessages() {
  fuzz::FuzzResetRandom();
  std::deque<std::pair<bool, Bytes>> queue; // (to the responder?, frame)
  Records to_responder;
  Records to_initiator;
  std::map<bool, Bytes> partial;
  auto send = [&queue](bool to_responder_side) {
    return [&queue, to_responder_side](std::vector<uint8_t> frame) {
      queue.emplace_back(to_responder_side, std::move(frame));
      return Roe<void>();
    };
  };
  bool initiator_done = false;
  bool responder_done = false;
  MshAdpHandshake initiator(MshAdpHandshake::Role::Initiator, fuzz::FuzzIdentity(0), send(true),
                            [&](Roe<MshAdpEstablished>) { initiator_done = true; });
  MshAdpHandshake responder(MshAdpHandshake::Role::Responder, fuzz::FuzzIdentity(1), send(false),
                            [&](Roe<MshAdpEstablished>) { responder_done = true; });
  if (!initiator.Start()) {
    Fail("the handshake did not start");
  }
  while (!queue.empty()) {
    auto [to_resp, frame] = std::move(queue.front());
    queue.pop_front();
    auto kind = AmpAdpCarrier::DecodeKind(frame);
    std::optional<std::pair<MshMessageType, Bytes>> whole;
    if (kind && *kind == AmpAdpPayloadKind::Msh) {
      auto type = AmpAdpCarrier::DecodeMshType(frame);
      auto body = AmpAdpCarrier::DecodeMshBody(frame);
      if (type && body) {
        whole.emplace(*type, std::move(*body));
      }
    } else if (kind && *kind == AmpAdpPayloadKind::MshChunk) {
      if (auto chunk = AmpAdpCarrier::DecodeMshChunk(frame)) {
        auto& [type, index, count, bytes] = *chunk;
        auto& part = partial[to_resp];
        part.insert(part.end(), bytes.begin(), bytes.end());
        if (index + 1 == count) {
          whole.emplace(type, std::move(part));
          part.clear();
        }
      }
    }
    if (!whole) {
      continue;
    }
    (to_resp ? to_responder : to_initiator).emplace_back(static_cast<uint8_t>(whole->first), whole->second);
    auto& to = to_resp ? responder : initiator;
    if (!to.HandleMsh(whole->first, whole->second)) {
      Fail("the handshake failed");
    }
  }
  if (!initiator_done || !responder_done) {
    Fail("the handshake did not complete");
  }
  return {to_responder, to_initiator};
}

void LinkDatagrams(const std::vector<Bytes>& sent) {
  Records as_sent;
  Records retagged;
  for (const auto& datagram : sent) {
    as_sent.emplace_back(0, datagram);
    retagged.emplace_back(1, datagram);
  }
  Write("link_datagrams", "dial", fuzz::JoinRecords(as_sent));
  Write("link_datagrams", "dial_retagged", fuzz::JoinRecords(retagged));
  Write("link_datagrams", "first", fuzz::JoinRecords({{0, sent.front()}}));
}

void AdpWireCodec(const std::vector<Bytes>& sent) {
  size_t plain = 0;
  size_t sealed = 0;
  for (const auto& datagram : sent) {
    auto type = adp::WireCodec::PeekType(datagram);
    if (!type) {
      continue;
    }
    if (adp::IsSealed(*type) && sealed < 3) {
      Write("adp_wire_codec", "sealed_" + std::to_string(sealed++), datagram);
    } else if (!adp::IsSealed(*type) && plain < 6) {
      Write("adp_wire_codec", "plain_" + std::to_string(plain++), datagram);
    }
  }
  const Bytes versions = {1, 2, 9};
  Write("adp_wire_codec", "version_negotiation", adp::WireCodec::EncodeVersionNegotiation(sent.front(), versions));
  adp::WirePacket close;
  close.type = adp::PacketType::Close;
  close.payload = adp::WireCodec::EncodeClosePayload(adp::CloseReason::UnsupportedMshVersion, versions);
  auto encoded = adp::WireCodec::Encode(close);
  if (!encoded) {
    Fail("cannot encode a close");
  }
  encoded->resize(encoded->size() + adp::kHmacBytes, 0);
  Write("adp_wire_codec", "close", *encoded);
}

void CarrierPayload(const Records& to_responder) {
  int n = 0;
  for (const auto& [type, body] : to_responder) {
    auto chunks = AmpAdpCarrier::EncodeMshChunked(static_cast<MshMessageType>(type), body);
    if (!chunks) {
      Fail("cannot encode an msh message");
    }
    for (const auto& chunk : *chunks) {
      Write("carrier_payload", "msh_" + std::to_string(n++), chunk);
    }
  }
  const auto sealed = AmpAdpCarrier::EncodeSealedHeader(true, 7, TrafficTier::Immediate);
  Bytes sealed_packet(sealed.begin(), sealed.end());
  sealed_packet.resize(sealed_packet.size() + adp::kPacketTagBytes + 8, 0x5a);
  Write("carrier_payload", "sealed", sealed_packet);
  Write("carrier_payload", "lane_data", AmpAdpCarrier::EncodeLaneData(3, sealed_packet));
  Write("carrier_payload", "lane_ack", AmpAdpCarrier::EncodeLaneAck(LaneAckFields{12, 0x5}));
  const auto join = AmpAdpCarrier::EncodeJoinHeader(TrafficTier::Leftover);
  Bytes join_packet(join.begin(), join.end());
  join_packet.resize(join_packet.size() + adp::kPacketTagBytes, 0x11);
  Write("carrier_payload", "join", join_packet);
}

void MshHandshakeSeeds(const Records& to_responder, const Records& to_initiator) {
  Write("msh_handshake", "as_responder", fuzz::JoinRecords(to_responder));
  Records as_initiator = to_initiator;
  if (!as_initiator.empty()) {
    as_initiator.front().first |= 0x80;
  }
  Write("msh_handshake", "as_initiator", fuzz::JoinRecords(as_initiator));
}

void CarrierFrames(const Records& to_responder) {
  Records frames;
  for (const auto& [type, body] : to_responder) {
    auto chunks = AmpAdpCarrier::EncodeMshChunked(static_cast<MshMessageType>(type), body);
    if (!chunks) {
      Fail("cannot encode an msh message");
    }
    for (const auto& chunk : *chunks) {
      frames.emplace_back(0, chunk);
    }
  }
  Write("carrier_frames", "handshake", fuzz::JoinRecords(frames));
  Write("carrier_frames", "hello", fuzz::JoinRecords({frames.front()}));
}

void CarrierLaneSeeds() {
  const Bytes inner = {1, 0, 0, 0, 9, 7, 7, 7};
  Records records;
  for (uint32_t seq = 1; seq <= 4; ++seq) {
    records.emplace_back(0, AmpAdpCarrier::EncodeLaneData(seq == 3 ? 5 : seq, inner));
  }
  records.emplace_back(0, AmpAdpCarrier::EncodeLaneAck(LaneAckFields{2, 0x1}));
  records.emplace_back(0, AmpAdpCarrier::EncodeLaneData(3, inner));
  records.emplace_back(0, AmpAdpCarrier::EncodeLaneAck(LaneAckFields{4, 0}));
  Write("carrier_lane", "in_and_out_of_order", fuzz::JoinRecords(records));
}

void ChannelZero() {
  CapabilityPayload offer;
  offer.local_peer_id = "QmFuzzDialer";
  auto own = FormatAdpMultiaddr(fuzz::FuzzStrangerAddress(), "QmFuzzDialer");
  if (!own) {
    Fail("cannot format a multiaddr");
  }
  offer.listen_multiaddrs = {*own,
                             "/dns4/node.example/udp/4001/adp/" + AdpMultiaddrVersionToken() + "/p2p/QmFuzzDialer"};
  offer.protocols = {"/fuzz/echo/1.0.0", "/pp/dht/1.0.0"};
  offer.amp_wire = adp::kWireVersion;
  offer.node_version = "9.12.0";
  offer.features = {"hop_data_lane"};
  offer.amp_features = {"amp-receiver-reports/1"};
  auto capability = CapabilityCodec::Encode(offer);
  auto rekey = SessionControlCodec::Encode(SessionRekeyMessage{SessionControlKind::RekeyRequest, 3});
  if (!capability || !rekey) {
    Fail("cannot encode channel 0's messages");
  }
  Write("channel_zero", "capability", *capability);
  Write("channel_zero", "rekey", *rekey);
  adp::ReceiverReport report;
  report.entries = {{10, 1000}, {11, 1003}, {13, 1010}};
  Write("channel_zero", "receiver_report", adp::ReceiverReportCodec::Encode(report));
}

void ChannelMuxSeeds() {
  ChannelFrame open;
  open.header.frame_type = ChannelFrameType::Open;
  open.header.channel_id = 1;
  open.open.protocol_id = "/fuzz/echo/1.0.0";
  open.open.channel_class = ChannelClass::Control;
  open.open.max_message_bytes = 65536;
  auto open_wire = ChannelWire::Encode(open);
  ChannelFrame other = open;
  other.header.channel_id = 3;
  other.open.protocol_id = "/not/served/1.0.0";
  auto other_wire = ChannelWire::Encode(other);
  ChannelHeader data_header;
  data_header.frame_type = ChannelFrameType::Data;
  data_header.channel_id = 1;
  data_header.channel_seq = 1;
  const Bytes hello = {'h', 'e', 'l', 'l', 'o'};
  const auto data_wire = ChannelWire::EncodeData(data_header, hello);
  ChannelHeader frag_header = data_header;
  frag_header.frame_type = ChannelFrameType::Frag;
  frag_header.channel_seq = 2;
  const Bytes half = {1, 2, 3, 4};
  auto frag0 = ChannelWire::EncodeFrag(frag_header, 77, 0, 2, 8, half);
  frag_header.channel_seq = 3;
  auto frag1 = ChannelWire::EncodeFrag(frag_header, 77, 1, 2, 8, half);
  ChannelFrame close;
  close.header.frame_type = ChannelFrameType::Close;
  close.header.channel_id = 1;
  close.header.channel_seq = 4;
  auto close_wire = ChannelWire::Encode(close);
  ChannelFrame reset;
  reset.header.frame_type = ChannelFrameType::Reset;
  reset.header.channel_id = 3;
  reset.reset_code = 1;
  auto reset_wire = ChannelWire::Encode(reset);
  if (!open_wire || !other_wire || !frag0 || !frag1 || !close_wire || !reset_wire) {
    Fail("cannot encode channel frames");
  }
  Write("channel_mux", "open_data_frag_close",
        fuzz::JoinRecords({{0, *open_wire}, {0, data_wire}, {0, *frag0}, {0, *frag1}, {0, *close_wire}}));
  Write("channel_mux", "unserved_then_reset", fuzz::JoinRecords({{0, *other_wire}, {0, *reset_wire}}));
}

void AdpMultiaddrSeeds() {
  const std::string wire = AdpMultiaddrVersionToken();
  const std::vector<std::pair<std::string, std::string>> texts = {
      {"ip4", "/ip4/203.0.113.7/udp/4001/adp/" + wire + "/p2p/QmFuzzDialer"},
      {"ip6", "/ip6/2001:db8::1/udp/4001/adp/" + wire + "/p2p/QmFuzzDialer"},
      {"dns4", "/dns4/node.example/udp/443/adp/" + wire + "/p2p/QmFuzzDialer"},
      {"no_peer", "/ip4/10.0.0.1/udp/1000/adp/" + wire},
      {"old_wire", "/ip4/10.0.0.1/udp/1000/adp/1.0.0/p2p/QmFuzzDialer"},
  };
  for (const auto& [name, text] : texts) {
    Write("adp_multiaddr", name, Bytes(text.begin(), text.end()));
  }
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <tests/fuzz directory>\n", argv[0]);
    return 2;
  }
  g_root = argv[1];
  const auto sent = DialerDatagrams();
  const auto [to_responder, to_initiator] = HandshakeMessages();
  LinkDatagrams(sent);
  AdpWireCodec(sent);
  CarrierPayload(to_responder);
  MshHandshakeSeeds(to_responder, to_initiator);
  CarrierFrames(to_responder);
  CarrierLaneSeeds();
  ChannelZero();
  ChannelMuxSeeds();
  AdpMultiaddrSeeds();
  return 0;
}
