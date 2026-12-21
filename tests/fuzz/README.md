# Amp's fuzz targets

Every decoder of bytes someone else wrote has a fuzz target (pp-specs cpp-source-layout CS027, § 15). They are
built by pp-cpp-common's `pp_fuzz_target()` (its `docs/FUZZ.md`): in the fuzz build (`-DPP_FUZZ=ON`, clang, the
sanitizers) each runs its seeds and a fixed number of inputs from a fixed seed; in every other build each replays
its seeds as a test.

```sh
CC=clang CXX=clang++ cmake -S . -B build-fuzz -DCMAKE_BUILD_TYPE=Release -DPP_FUZZ=ON \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=undefined -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
cmake --build build-fuzz --target pp_fuzz_targets
ctest --test-dir build-fuzz -L fuzz --output-on-failure
```

A target calls a decoder as its caller does, so one target covers the helpers below it. Targets that take several
pieces in a row (datagrams, frames, messages) read their input as records (`support/fuzz_records.h`). Every random
byte comes from a stream reset for each input (`support/amp_fuzz_host.h`), so a run repeats.

## The decoders and their targets

By who can send the bytes, strangers first.

| Who sends it | Decoder (its caller) | Target |
|---|---|---|
| Anyone on the internet | `Endpoint` datagram handling: `WireCodec::PeekType`/`PeekAssoc`, `HmacBinder::Verify`, `WireCodec::Decode`, `DecodeVersionNegotiation`, `DecodeClosePayload`, `Connection`'s datagrams and keepalives, the reliable layer; `PeerLink::HandleAdpPayload` and the handshake behind it | `link_datagrams` |
| Anyone on the internet | `WireCodec`: `Decode`, `DecodeSealedHeader`, `DecodeVersionNegotiation`, `DecodeClosePayload` (round trips) | `adp_wire_codec` |
| Anyone (directly or through a relay) | `AmpAdpCarrier`: `DecodeKind`, `DecodeMshType`/`DecodeMshBody`/`DecodeMshChunk`, `DecodeSealedHeader`, `DecodeLaneData`/`DecodeLaneAck`, `DecodeJoin`; `MshMessages`: `DecodeHello`/`DecodePayload`/`DecodeFinished` (round trips) | `carrier_payload` |
| Anyone | `MshAdpHandshake::HandleMsh` (both roles) | `msh_handshake` |
| A stranger through a circuit relay | `PeerLink::HandleCarrierFrame`: lane frames, MSH pieces (`PushMshChunk`), the handshake | `carrier_frames` |
| A stranger through a circuit relay | `CarrierLane::OnData` / `OnAck`, as `PeerLink::HandleLaneFrame` calls them | `carrier_lane` |
| A peer after the handshake (anyone) | Channel 0, as `PeerLinkManager::OnCh0Data` reads it: `SessionControlCodec`, `ReceiverReportCodec`, `CapabilityCodec`, and `DialBook::IngestRemoteAddrs` | `channel_zero` |
| A peer after the handshake (anyone) | `ChannelMux::OnFrameInbound`: `ChannelWire::Decode` (and `DecodeLenUtf8Le`), opens, data, close, reset, FRAG through `MessageReassembly` | `channel_mux` |
| Offers, records, rows, candidates | `ParseAdpMultiaddr`, `PeerIdFromMultiaddr` | `adp_multiaddr` |

Sealed traffic is reached with bytes only a peer holding the session's keys can make, so the targets reach its
refusal and decode its headers, and what it opens is read by `channel_zero` and `channel_mux`. That holds for
`Connection::OpenDatagram` (UDP), `PeerLink::DeliverSealedCarrierWire` (a carrier's sealed frames) and a tier
carrier's Join (`PeerLink::AcceptTierCarrier`, `HandleTierCarrierFrame`), whose tag is made with the session's keys:
`DecodeJoin` and the sealed headers are fuzzed in `carrier_payload`, and the paths past the key check aren't fuzzed.

## Seeds

`tests/fuzz/<target>/`, one input per file, written by `make_seeds.cpp` from a real dial and handshake and from Amp's
own encoders (pp-specs has no vectors for Amp's wire):

```sh
cmake --build <build> --target pp_amp_fuzz_seeds && <build>/tests/fuzz/pp_amp_fuzz_seeds tests/fuzz
```

It writes the same bytes every time. An input kept after a fault is named for what it found and stays for good.
