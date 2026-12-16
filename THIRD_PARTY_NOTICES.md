# Third-party notices: pp-cpp-amp

pp-cpp-amp carries no third-party code that can reach a consumer's binary or package: nothing is vendored here,
and the library links no third-party library. Its own tests take googletest through the pp-cpp-third-party pin, which
lists it. The network lab's container image (`tools/lab/Dockerfile`) installs operating-system packages, which carry
their own notices.

A product that pins this repository joins this file to its own notices, as for every repository it pins (pp-specs
cpp-source-layout CS023). `UPSTREAM.json` lists the components below, and `scripts/check_third_party_notices.py`
(pp-cpp-common's, copied unchanged) keeps this file in step with it and with what is vendored and fetched. pp's own
repositories, pinned in `cmake/PpPins.cmake`, carry their own file.

## Build and test only

### GoogleTest

- **Version:** 1.14.0 (tag `v1.14.0`)
- **Source:** https://github.com/google/googletest
- **Licence:** `BSD-3-Clause`
- **In this repository:** `cmake/consumers/basic/CMakeLists.txt`: the CI consumer check's own googletest
- **Changed by pp:** no
