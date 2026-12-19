# Building pp-cpp-amp

## On its own

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

As the top-level project it builds its tests (`PP_AMP_BUILD_TESTS`) and its lab node (`PP_AMP_BUILD_LAB`), both on
by default there; the tests take googletest from pp-cpp-third-party. pp-cpp-common and pp-cpp-crypto come in at the
pins in [`cmake/PpPins.cmake`](../cmake/PpPins.cmake): `-DPP_CPP_COMMON_SOURCE_DIR=<checkout>` (or `_CRYPTO_`) builds
against a local one instead, and `-DPP_SIBLINGS_DIR=..` against checkouts beside this one. Nothing is taken from a
sibling folder unless asked.

## Inside another project

Add the repository's root, at a release tag (pp-specs
[cpp-source-layout § 8](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md)):

```cmake
include(FetchContent)
FetchContent_Declare(pp_cpp_amp
  GIT_REPOSITORY https://github.com/people-post/pp-cpp-amp.git
  GIT_TAG v9.12.0)
FetchContent_MakeAvailable(pp_cpp_amp)   # or add_subdirectory(<checkout>), or pp_pin + pp_pin_make_available
target_link_libraries(your_target PRIVATE pp_amp_link)
```

What it needs and what it reads:

- **CMake** 3.24 or newer.
- **Languages:** C and C++ (`project()` must enable both; pp-cpp-crypto's own needs apply too, see its docs/BUILD.md).
  **C++20**.
- **pp-cpp-common** and **pp-cpp-crypto**: a build that already has `pp_common` / `pp_crypto` keeps its own; a build
  that pinned them first (`pp_pin`) keeps its tags; otherwise this repository's pins are fetched.
- **Windows:** its targets carry `NOMINMAX`. It does not choose the MSVC runtime library: the consumer's setting
  applies.
- **Options:** `PP_AMP_BUILD_TESTS` and `PP_AMP_BUILD_LAB` (default: on only as the top-level project; with the tests
  on, a googletest the build already has, `GTest::gtest`, is used as it is), and the pins' variables
  (`PP_CPP_COMMON_GIT_TAG`, `PP_CPP_COMMON_SOURCE_DIR`, `PP_CPP_CRYPTO_GIT_TAG`, `PP_CPP_CRYPTO_SOURCE_DIR`,
  `PP_SIBLINGS_DIR`).
- It sets no cache value of anyone else's and no directory-wide definitions.

CI's `consumer` job configures and builds [`cmake/consumers/basic`](../cmake/consumers/basic/CMakeLists.txt), a project
that defines its own googletest first and then adds this repository this way, and configures it again with the tests
on.

## Pins

[`cmake/PpFetchPin.cmake`](../cmake/PpFetchPin.cmake) is a byte-for-byte copy of pp-cpp-common's, the canonical one, at
the pinned tag; `scripts/check_common_cmake_copies.sh` checks it (CI's format job). A change to it goes to pp-cpp-common
first.
