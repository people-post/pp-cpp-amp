# Fuzz targets of Amp's decoders of outside bytes (pp-specs cpp-source-layout CS027), built by pp-cpp-common's
# pp_fuzz_target() (its docs/FUZZ.md): with -DPP_FUZZ=ON (clang) libFuzzer runs each from a fixed seed on every pull
# request; in every other build each replays its seeds as a test. README.md lists the decoders and their targets.

if(NOT COMMAND pp_fuzz_target)
  message(FATAL_ERROR "pp-cpp-amp's fuzz targets need pp_fuzz_target() from pp-cpp-common >= v1.14.0")
endif()

# What the targets stand on: Amp's libraries with the internal headers, an identity, a host on in-memory I/O.
add_library(pp_amp_fuzz_support STATIC support/amp_fuzz_host.cpp)
target_include_directories(pp_amp_fuzz_support PUBLIC ${PP_AMP_SOURCE_ROOT}/include ${PP_AMP_INTERNAL_INCLUDE_DIR}
                                                      ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pp_amp_fuzz_support PUBLIC pp_amp_link pp_amp_l3 pp_amp_l2 pp_amp_l1 pp_crypto sodium pp_common)

# Bytes any stranger on the internet can send (README.md, group A).
pp_fuzz_target(pp_amp_fuzz_link_datagrams
  SOURCES link_datagrams_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS link_datagrams
  MAX_LEN 16384)
pp_fuzz_target(pp_amp_fuzz_adp_wire_codec
  SOURCES adp_wire_codec_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS adp_wire_codec)
pp_fuzz_target(pp_amp_fuzz_carrier_payload
  SOURCES carrier_payload_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS carrier_payload)
pp_fuzz_target(pp_amp_fuzz_msh_handshake
  SOURCES msh_handshake_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS msh_handshake
  MAX_LEN 16384)

# Bytes a stranger sends through a circuit relay (group B).
pp_fuzz_target(pp_amp_fuzz_carrier_frames
  SOURCES carrier_frames_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS carrier_frames
  MAX_LEN 16384)
pp_fuzz_target(pp_amp_fuzz_carrier_lane
  SOURCES carrier_lane_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS carrier_lane)

# Bytes from a peer once the handshake is done — anyone can complete one (group C).
pp_fuzz_target(pp_amp_fuzz_channel_zero
  SOURCES channel_zero_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS channel_zero)
pp_fuzz_target(pp_amp_fuzz_channel_mux
  SOURCES channel_mux_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS channel_mux)

# A multiaddr's text, from offers, records, rows and candidates (group D).
pp_fuzz_target(pp_amp_fuzz_adp_multiaddr
  SOURCES adp_multiaddr_fuzz.cpp
  LINK pp_amp_fuzz_support
  SEEDS adp_multiaddr)

# Writes the seeds above from Amp's own encoders and a real handshake: `cmake --build <dir> --target
# pp_amp_fuzz_seeds && <dir>/tests/fuzz/pp_amp_fuzz_seeds <this directory>`. Not part of a build.
add_executable(pp_amp_fuzz_seeds EXCLUDE_FROM_ALL make_seeds.cpp)
target_link_libraries(pp_amp_fuzz_seeds PRIVATE pp_amp_fuzz_support)
