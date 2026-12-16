# Third-party notices

What third-party code this repository carries, so that a product that pins it can credit the authors (pp-specs
cpp-source-layout CS023, README § 11). `UPSTREAM.json` records each component; pp-cpp-common's
`scripts/check_third_party_notices.py`, copied here, keeps both in step with what is vendored and fetched. pp's own
repositories, pinned in `cmake/PpPins.cmake`, carry their own file.

## Can reach a binary

None: no third-party code or asset from this repository ends up in a consumer's binary or package.

## Build and test only (not shipped)

- **googletest**, BSD-3-Clause, <https://github.com/google/googletest>. This repository's tests take it through the
  pp-cpp-third-party pin, which lists it.
  - **Fetched:** `https://github.com/google/googletest.git` at `v1.14.0` by `cmake/consumers/basic` (the
    consumer build check).
- The network lab's container image (`tools/lab/Dockerfile`) installs Debian packages, which carry their own notices.
