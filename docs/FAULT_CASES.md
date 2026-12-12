# AMP fault / bad-network cases

Correctness coverage for lossy, corrupt, reordered, and duplicate traffic.
Performance under loss lives in [PERF_CASES.md](PERF_CASES.md) (B1). This matrix is **pass/fail**.

## Design rules

1. **Deterministic first** — `DropNext(N)`, seeded reorder/dup. Probabilistic rates only as soak.
2. **One primary fault per case** — plus a small combo row (loss + reorder).
3. **Outcomes**
   - **Survive**: payload eventually delivered; link stays connected
   - **Reject**: no crash, no false accept; fail clean or ignore junk
4. **Layer placement**
   - Wire / HMAC / AEAD mutilation → L1 / L2 unit
   - FRAG reassembly / dup frag → L3 unit
   - “App message still arrives” → `tests/integration/` (`AmpIntegrationTest`)

Injection knobs:

- `MemoryDatagramIo` — in-process hub with drop / dup / reorder
- `LossyDatagramIo` — same injection API decorating any `DatagramIo` (including `OsUdpDatagramIo`)
- `AmpIntegrationHarness` — `ConfigureLoss` / `ConfigureReorder` / `ConfigureDup` / `FlushReorder` /
  `ClearFaultInjection` (Memory path)

## Case matrix

| ID | Fault | When | Payload | Expect | Layer | Status |
|----|-------|------|---------|--------|-------|--------|
| **N1** | Drop next N | Steady | Small Reliable | Survive (rtx) | L1 + integ | **landed** (`DeliverUnderLoss`, `ReliableDataSurvivesLoss`) |
| **N2** | Drop rate 15% | Steady | Multi Reliable | Survive | L1 + perf | **landed** (`DeliverUnderDropRate`; perf B1) |
| **N2s** | Drop rate 5/10/20% × seeds | Steady | 64 Reliable | Survive soak | L1 | **landed** (`DeliverUnderMultiRateDropSoak`) |
| **N3** | Drop BestEffort | Steady | Realtime / BE | No rtx; loss OK | L1 | **landed** (`BestEffortNoRtxOnDrop`) |
| **N4** | Reorder (permute) | Steady | Multi-packet Reliable | Survive, app-ordered | Integ | **landed** (`ReliableDataSurvivesReorder`) |
| **N5** | Reorder FRAG | Steady | Multi-frag Bulk | Survive | L3 unit + integ | **landed** (`AssemblesOutOfOrder`, `BulkFragSurvivesReorder`) |
| **N5b** | Drop next N | Steady | Multi-frag Bulk | Survive | Integ | **landed** (`BulkFragSurvivesLoss`) |
| **N6** | Dup rate | Steady | Reliable | Survive once | L1 + integ | **landed** (`DeliverUnderDup`, `ReliableDataSurvivesDup`) |
| **N7** | Replay / late seq | Steady | BE + Reliable | Reject duplicate | L1 | **landed** (replay / dup-ACK) |
| **N8** | Bit-flip / truncate wire | Any | Encoded ADP | Reject, no crash | L1 | **landed** (mutilator + HMAC) |
| **N9** | Tamper sealed / Finished | HS / post | MSH / AEAD | Reject | L2 | **landed** |
| **N10** | Garbage mid-HS | Handshake | Raw + MSH-shaped | Raw: recover. An unknown MSH type: dial fails clean at once (the Close says handshake failed) | Integ | **landed** (Adv03, Adv03b) |
| **N11** | Sealed garbage flood | Post-assoc | Invalid AEAD | Stay up; good data works | Integ | **landed** (Adv06) |
| **N12** | Partial FRAG bomb | Post-open | Incomplete frags | Bound memory; sweep | Integ | **landed** (Adv08) |
| **N12b** | Oversized message | Post-open | FRAG declaring more than the reader's `max_message_bytes` | Channel RESET at the first fragment (`bad-message`); sender stops | L3 unit | **landed** (`MessageOverTheReadersLimitResetsTheChannel`) |
| **N13** | Loss + reorder | Steady | Reliable + Bulk FRAG | Survive | Integ | **landed** (`ReliableAndBulkSurviveLossPlusReorder`) |
| **N14** | Loss during rekey | Grace window | Mixed epochs | Survive; post-rekey data OK | Integ | **landed** (`RekeySurvivesLoss`) |
| **N15** | Path migrate + loss | Mid-session | Reliable | Survive on new/primary path | Integ | **landed** (`PathMigrateSurvivesLoss`) |
| **N16** | OsUdp + DropNext / rate / reorder | Steady | Reliable | Survive (real sockets) | L1 | **landed** (`AdpOsUdpFaultTest.*`; Bind fail → skip) |
| **N17** | Peer vanishes while a hot link sends to it; or the sender's own network goes for 8 s | Steady | BestEffort | Vanished: evicted `unresponsive` after the unanswered-send window + grace (~17 s), not the hot window (50 s). An 8 s outage: ridden through. A live receive-only peer is kept | Link | **landed** (`PeerLinkTest.AHotLinkWhoseSendsGoUnansweredIsEvictedAfterTheWindowAndTheGrace`, `AShortOutageWhileSendingIsRiddenThrough`, `ALinkThatSendsToALivePeerThatOnlyReceivesIsKept`, `TheUnansweredSendWindowIsTunable`, `UnansweredSendsAreNotProbedWhenTurnedOff`) |
| **N18** | An idle warm/hot link whose peer let it go (or vanished): its keepalives' echoes never come | Idle | none | Evicted `unresponsive` within the unanswered-send window + grace after its next keepalive (≤ 37 s hot), not its liveness window (50 s hot, 150 s warm): a keepalive asks for an echo, so it is a send that expects an answer. A live peer's echo keeps it. Found by the lab (A1: a warm device behind a carrier's NAT, its peer gone) | Link | **landed** (`PeerLinkTest.AnIdleLinkWhoseKeepalivesGoUnansweredIsEvictedAsUnresponsive`, `AnIdleLinkToALivePeerIsKept`) |

## L1 Reliable in-order delivery

`Connection` holds out-of-order Reliable payloads and delivers contiguous seqs only to `OnMessage`
(`DeliverReliableInOrder`). BestEffort still delivers immediately (may be OOO).

This unlocks multi-FRAG Bulk under loss and true UDP permute E2E (L3 still requires contiguous
`channel_seq`, which L1 now guarantees for Reliable).

## Priority fill order

1. **N4 / N5 / N6** — done.
2. **N13** — done.
3. **L1 in-order Reliable** — done.
4. **N2 / N14 / N15** — done.
5. **N2s multi-rate soak + N16 OsUdp under loss** — done.

## Case template

```text
Given: associated link, open channel (ControlJson | Bulk)
Fault: DropNext(N) | ConfigureReorder(window, seed) | ConfigureDup(rate, seed) | Inject*
Traffic: send M messages / one large FRAG
Drive: FlushReorder; ClearFaultInjection; AdvanceMs(rtx) × K
Assert:
  - received == sent (Survive)  OR  no false Connected / no crash (Reject)
```

## Harness notes

- Apply fault injection **after** associate / channel open (handshake needs a clean path).
- Prefer **fixed seeds** in CI; log seed on failure for soak runs.
- After the fault burst, call `ClearFaultInjection` / clear reorder so retransmits are not stranded.
- OsUdp fault tests soft-skip when `Bind` fails (restricted environments).
- Do not re-test HMAC bit-flip at integration if L1 already owns that invariant.

## Layout

| Area | Location |
|------|----------|
| L1 unit | `src/L1/tests/` |
| L2 unit | `src/L2/tests/` |
| L3 unit | `src/L3/tests/` |
| Integration | `tests/integration/amp_integration_test.cpp` |
| Harness | `tests/support/amp_integration_harness.h` |
| Lossy decorator | `include/amp/L1/LossyDatagramIo.h` |
| Perf under loss | `tests/perf/` + [PERF_CASES.md](PERF_CASES.md) B1 |
