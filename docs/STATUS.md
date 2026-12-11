# Status

What is left to do in this library. Everything else the stack's design called for is built: the four layers, the link
plane, wire v2 ([A029](DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag)), the nested
Session over a carrier ([A024](DECISIONS.md#a024--amp-call-media-over-circuit--nested-session)), and the test matrices
under [testing/](testing/TEST_MATRIX.md) except the rows below.

> Collected from the stack's earlier plan (its next steps and phases), the deferred rows of the test matrices, and
> what [A029](DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag) left open. Only the
> library's own work is here; a host's adoption phases are the host's.

## Open

| Item | What | From |
|------|------|------|
| **Traffic classes, phase 1** | Built in v8.1: presets on channels, the scheduler over each link's waiting frames, per-class counts and a class per message, tier-1 posts first on the io lane, transfer budgets (Background paused while tier 1 is busy). Phase 2: the uplink pacer (v8.2: one rate per device, best-effort frames queued past it, deadline drops); receiver reports (v8.3: negotiated, channel 0, leading byte 5); congestion control (v8.4: a delay-based controller per path, acting only on congestion; tier 3 a scavenger); send budgets to producers (v8.5: `SendBudget(link)`). Phase 3: each channel keeps its own order (v9.0: no wire change). Phase 4: forwarded traffic keeps its class, within a share (v9.1); circuit carriers per tier and forwarding bridges (v9.2); the hop's and the media relay's use of them are pp-cpp-mesh's. Phase 6: the device's traffic policy, held classes waiting on every link (v9.3); which to hold is the host's. Later phases (pacing and congestion control, per-stream ordering, relays) are the program's | pp-specs [traffic-classes](https://github.com/people-post/pp-specs/tree/main/programs/traffic-classes) § 14 |
| **A-INT-10** (stretch) | An integration test of the handshake under loss: an MSH chunk lost and resent by ADP's reliable delivery. The fault matrix still starts its faults after the handshake ([FAULT_CASES](FAULT_CASES.md)) | [TEST_MATRIX](testing/TEST_MATRIX.md#failure-propagation-matrix) |

## Left open by a decision (not planned)

- **Key-phase bit** in the packet's type byte, to tell which key a packet uses during a rekey's grace window instead of
  trying the old key when the new one fails. Optional while no product path rekeys; not built
  ([A029](DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag), *How H1 is built*).
- **The outer frame header of a circuit packet** (at most ~9 B of the 59 B around a 1:1 circuit's inner frame): the
  only part left to trim after H3 was withdrawn, "as a separate change if ever" (A029, *H3 withdrawn*).

## Not this library's

Open items that are a host's, listed so they are not looked for here: listen policy and mDNS-only edge cases (LAN
discovery is a host's), the org seed's UDP port, and moving L4 teardown out of frame callbacks into the
parent ([A027](DECISIONS.md#a027--parent-only-destroy-l3l4-ownership-hierarchy) follow-on: call media, media relay
and circuit are a host's code).
