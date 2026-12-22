# Agent guide for pp-cpp-amp

Read the [common agent guide](https://github.com/people-post/pp-specs/blob/main/agents/COMMON.md) first. This file adds
what is specific to this repository.

## What this repository is

Amp, the association mesh protocol stack (`pp::amp`, headers under `include/amp/`): the ADP wire (L1), the MSH session
(L2), the channel mux (L3), and the link layer a host drives (`AmpRuntime`, `AmpDriver`, `AmpStack`). It carries
sealed channels between peers; it knows no peers' roles, no discovery and no product.

## What it builds on

All pinned in `cmake/PpPins.cmake`:

- pp-cpp-common: the runtime, `Error` / `Roe`, executors, metrics;
- pp-cpp-crypto: sodium, the AEAD, keys and PeerIds;
- pp-cpp-third-party: googletest, for tests.

Nothing else. A new dependency is a design decision, not a build change.

No third-party code ships from here; `THIRD_PARTY_NOTICES.md` and `UPSTREAM.json` say so and list the test-only
googletest (pp-specs cpp-source-layout CS023). `scripts/check_third_party_notices.py` (pp-cpp-common's, copied
unchanged) keeps them true.

## Docs

- [README.md](README.md): the layout, the docs table, the targets, "Versions".
- [docs/architecture/STACK.md](docs/architecture/STACK.md): start here; the layers, objects and lifetimes.
- [docs/HOST_API.md](docs/HOST_API.md): what a host uses; supported, testing and internal headers.
- `docs/contracts/`: the normative wire (ADP, AMP-SESSION, AMP-CHANNEL).
- `docs/architecture/`: design, ownership, keepalive, the link plane, and the decisions (A001–A029).
- `docs/ops/TUNING.md`, and `docs/testing/` (test matrices, fault and perf cases).
- `projects/`: stream-transport (proposed, not built).

## Build, test and checks

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build -j8
./scripts/check_format.sh                 # clang-format 23.1.5; --fix to format
./scripts/check_common_cmake_copies.sh    # cmake/PpFetchPin.cmake is pp-cpp-common's, at the pin
python3 scripts/check_log_text.py         # ids and addresses in log lines go through LogId / LogAddress (pp-cpp-common's)
```

Tests (`PP_AMP_BUILD_TESTS`) and the lab node (`PP_AMP_BUILD_LAB`, `tools/lab`) are on when this is the top-level
project. `-DPP_SIBLINGS_DIR=..` builds against local checkouts; see [docs/BUILD.md](docs/BUILD.md). CI builds and tests
on Linux, Windows and macOS (a draft or non-platform PR: Linux only), runs an address and undefined-behaviour sanitizer
build (Debug) and the fuzz targets under libFuzzer (`tests/fuzz/`), and builds `cmake/consumers/basic`; `required` gathers them, and docs-only changes skip the builds.
`lab-nightly` runs the lab.

## Rules here

- **The wire is a contract.** `docs/contracts/` is normative, and a change to it holds against released versions: a
  peer on the last release still talks to this one. A mixed-version run goes with any wire change.
- **Headers have three kinds** ([HOST_API](docs/HOST_API.md)): supported and testing under `include/amp/`, internal
  under `src/internal/amp/`, never installed. Don't move an internal header into `include/` to reach it; give the host
  what it needs on the supported surface. `amp_supported_headers_stand_alone` checks the two roots.
- **A consumer's build breaking is a major:** a removed or renamed function, type or field, or a changed meaning.
  Deprecate in the doc comment, not with `[[deprecated]]`: consumers build with warnings as errors.
- **Tests drive the stack by hand** on a virtual clock; white-box tests may include `src/internal`, anything a host does
  goes through the supported surface.
- **Decision ids never change** (A001–A029, kept when they moved to `docs/architecture/`).

## Common tasks

| Task | Where to look |
|------|---------------|
| A wire change | `docs/contracts/`, `src/L1/`, `src/L2/`, `src/L3/` |
| Links, dialling, the driver | `src/link/`, [docs/architecture/STACK.md](docs/architecture/STACK.md) |
| A host-facing change | `include/amp/`, [docs/HOST_API.md](docs/HOST_API.md) |
| Tuning, budgets, keepalive | [docs/ops/TUNING.md](docs/ops/TUNING.md), [docs/architecture/KEEPALIVE.md](docs/architecture/KEEPALIVE.md) |
| A fault or perf case | `docs/testing/`, `tests/integration/`, `tests/perf/` |
| A decoder of outside bytes (its fuzz target) | [tests/fuzz/README.md](tests/fuzz/README.md) |
| A lab scenario | `tools/lab/` |
| Release | README, "Versions": version bump last, tag the green merge commit |
