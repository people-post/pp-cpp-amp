# AMP link layer functional test matrix

**Tier:** A (link unit tests on `MemoryDatagramIo`; no Tier B adversarial matrix)  
**Contract:** [STACK.md](../architecture/STACK.md) · **Design:** [DECISIONS.md](../architecture/DECISIONS.md) (A025, A026)  
**Suite:** `pp_amp_link_test` (`src/link/tests/`)

Tier B cross-layer integration: [TEST_MATRIX.md](TEST_MATRIX.md) → `pp_amp_integration_test`.

## Multiaddr

| ID | Requirement | gtest | Status |
|----|-------------|-------|--------|
| LINK-A-01 | ADP multiaddr parse/format | `AdpMultiaddrTest.ParseAndFormatRoundTrip` | done |

## Association + channels

| ID | Requirement | gtest | Status |
|----|-------------|-------|--------|
| LINK-L-01 | EnsureAssociation over memory I/O | `PeerLinkTest.EnsureAssociationOverMemoryIo` | done |
| LINK-L-02 | OpenChannel DATA round-trip | `PeerLinkTest.OpenChannelDataRoundTrip` | done |
| LINK-L-03 | AmpRuntime pump drives assoc | `AmpRuntimeTest.PumpDrivesAssociationRoundTrip` | done |
| LINK-L-04 | Inbound link rekeys to registered alias | `PeerLinkTest.InboundLinkRekeysToRegisteredAlias` | done |

## Capability (ch0 over link)

| ID | Requirement | gtest | Status |
|----|-------------|-------|--------|
| LINK-C-01 | Capability exchange after assoc | `PeerLinkTest.CapabilityExchangeAfterAssociation` | done |
| LINK-C-02 | Ingest enables PeerId dial | `PeerLinkTest.CapabilityIngestEnablesPeerIdDial` | done |

## Dual-dial election

| ID | Requirement | gtest | Status |
|----|-------------|-------|--------|
| LINK-D-01 | One Connected link per PeerId | `PeerLinkTest.DualDialElectsOneConnectedLinkPerPeerId` | done |

## AmpStack

| ID | Requirement | gtest | Status |
|----|-------------|-------|--------|
| LINK-S-01 | Create + associate via stacks | `AmpStackTest.CreateAndAssociateViaStacks` | done |
