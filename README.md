# pp-cpp-amp

Association mesh protocol stack (ADP L1 wire, MSH L2 session, L3 channel mux, link layer).

Depends only on [pp-cpp-common](https://github.com/people-post/pp-cpp-common) and [pp-cpp-crypto](https://github.com/people-post/pp-cpp-crypto).

## Layout

```
include/amp/          The host API: supported headers (L1/, L3/, link/) and testing ones (testing/, L1's test IOs)
src/internal/amp/     Internal headers (L1/, L2/, L3/, link/): Amp's own include path, not installed (v8)
src/L1/               L1 implementation + unit tests
src/L2/               L2 implementation + unit tests
src/L3/               L3 implementation + unit tests
src/link/             Link layer + unit tests
tests/support/        Tier B test harness (PeerId stub)
tests/integration/    Cross-layer integration tests
tests/fuzz/           Fuzz targets of every decoder of outside bytes, and their seeds
```

Consumers include headers as `#include "amp/link/AmpRuntime.h"` (include root is `include/`). Only the supported and
testing headers are there; since v8 an internal one (`amp/link/PeerLinkManager.h`, `amp/L3/ChannelMux.h` …) is not on
a consumer's include path. What a host uses, and what replaced each escape: [docs/HOST_API.md](docs/HOST_API.md).

**Versions:** v8.0.0 is a major (the hard cut): the escapes and old forms are gone, internal headers are private,
`OpenChannel` by key prefers a direct link over a relayed one, budgets are on by default
([HOST_API § v8](docs/HOST_API.md#v8-what-left-and-what-to-use-instead)). A release bumps the version as the last
commit of its feature PR (`chore: vX.Y.Z`), not in a chore PR of its own as before; the merge commit is tagged
`vX.Y.Z` once every check of the PR has passed.

## Docs

| Doc | What |
|-----|------|
| [docs/architecture/STACK.md](docs/architecture/STACK.md) | **Start here.** The big picture and layer map: layers, objects, failure propagation, QoS, security, channel 0, circuits, addressing; the product entry (`AmpRuntime`) and the lifetimes product code can rely on |
| [docs/contracts/ADP.md](docs/contracts/ADP.md) | L1 wire (normative): packets, version negotiation, addresses |
| [docs/contracts/AMP-SESSION.md](docs/contracts/AMP-SESSION.md) | L2 session (normative): MSH handshake, keys, sealing packets, rekey |
| [docs/contracts/AMP-CHANNEL.md](docs/contracts/AMP-CHANNEL.md) | L3 channels (normative): frames, lifecycle, channel 0, fragmentation, policies, the nested Session carrier, ownership |
| [docs/architecture/DESIGN.md](docs/architecture/DESIGN.md) | L1 design: threat model, API, I/O (and the retired wire v1) |
| [docs/architecture/DECISIONS.md](docs/architecture/DECISIONS.md) | Why: the stack's decisions (A001–A029, the transport's; ids unchanged since they moved here) |
| [docs/testing/](docs/testing/TEST_MATRIX.md) | Test matrices: [Tier B](docs/testing/TEST_MATRIX.md) across layers; Tier A per layer, [L1](docs/testing/L1_TEST_MATRIX.md), [L2](docs/testing/L2_TEST_MATRIX.md), [L3](docs/testing/L3_TEST_MATRIX.md), [link](docs/testing/LINK_TEST_MATRIX.md) |
| [docs/testing/FAULT_CASES.md](docs/testing/FAULT_CASES.md) | Fault / bad-network correctness matrix (N1–N16) |
| [docs/testing/PERF_CASES.md](docs/testing/PERF_CASES.md) | Performance case matrix and scaffold (`pp_amp_perf`) |
| [docs/architecture/OWNERSHIP.md](docs/architecture/OWNERSHIP.md) | Ownership boundary: what Amp shares, what is the product's L4 |
| [docs/HOST_API.md](docs/HOST_API.md) | **The host API:** what a host is given (a node, one driver, a dial, a channel, a snapshot, budgets), which headers are supported or testing (the internal ones are private since v8), and what replaced each escape — v8's migration table |
| [docs/architecture/ADR_LINK_PLANE.md](docs/architecture/ADR_LINK_PLANE.md) | Link plane ADR |
| [projects/stream-transport/DESIGN.md](projects/stream-transport/DESIGN.md) | Stream transport for networks without UDP (TCP / TLS / WebSocket, Bluetooth; proposed, not built) |
| [docs/architecture/KEEPALIVE.md](docs/architecture/KEEPALIVE.md) | NAT / association keepalive |
| [docs/architecture/YIELDING.md](docs/architecture/YIELDING.md) | Yielding work: dials and links for others' work give way to the host's own at the dial cap and a full table |
| [docs/ops/TUNING.md](docs/ops/TUNING.md) | Tunable transport policy (`PeerLinkConfig::adp` / `::mux` / `::budgets`) |

The stack's design history, contracts and test matrices live here, with the code they describe.

## Build

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
```

Tests and the lab node are on when this is the top-level project. pp-cpp-common and pp-cpp-crypto come at the pins in
`cmake/PpPins.cmake`; `-DPP_CPP_COMMON_SOURCE_DIR=` / `-DPP_CPP_CRYPTO_SOURCE_DIR=` (or `-DPP_SIBLINGS_DIR=..`) build
against local checkouts. Building inside another project, and the pins: [docs/BUILD.md](docs/BUILD.md).

## CMake targets

| Target | Layer |
|--------|-------|
| `pp_amp_l1` | L1 ADP wire |
| `pp_amp_l2` | L2 MSH session |
| `pp_amp_l3` | L3 channel mux |
| `pp_amp_link` | Link layer: `AmpStack`, `AmpRuntime`, `AmpDriver` — what a host links |

## Tests

About 520 tests across the ctest targets (`pp_amp_l1_test` … `pp_amp_integration_test`, `pp_amp_perf`, and `amp_supported_headers_stand_alone`, which checks the two header roots). Unit tests are co-located per layer; integration tests live under `tests/integration/`. White-box tests of internal classes take `src/internal` on their include path; anything a host does, they do through the supported surface.

Performance harness (A–F matrix + C5/D3/E4/OsUdpAmp): `pp_amp_perf` under `tests/perf/` — see [docs/testing/PERF_CASES.md](docs/testing/PERF_CASES.md).

Bad-network / adversarial correctness IDs: [docs/testing/FAULT_CASES.md](docs/testing/FAULT_CASES.md).

## Formatting

Every first-party C/C++ source is formatted with [`.clang-format`](.clang-format) by exactly clang-format 23.1.5 (`pip install clang-format==23.1.5`; other versions format differently). Run `./scripts/check_format.sh --fix` before committing; CI fails on an unformatted file. Vendored code is left as it came.
