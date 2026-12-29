set(_PP_AMP_TEST_SUPPORT
  ${PP_AMP_SOURCE_ROOT}/tests/support/amp_harness_support.cpp
  ${PP_AMP_SOURCE_ROOT}/tests/support/amp_test_harness.cpp
  ${PP_AMP_SOURCE_ROOT}/tests/support/amp_integration_harness.cpp)

add_executable(pp_amp_integration_test
  amp_integration_test.cpp
  accept_from_handshake_test.cpp
  dropped_dial_test.cpp
  ${_PP_AMP_TEST_SUPPORT})

target_include_directories(pp_amp_integration_test PRIVATE
  ${PP_AMP_SOURCE_ROOT}/include
  ${PP_AMP_INTERNAL_INCLUDE_DIR}
  ${PP_AMP_SOURCE_ROOT}/tests)

target_link_libraries(pp_amp_integration_test PRIVATE
  GTest::gtest
  GTest::gtest_main
  pp_amp_link
  pp_crypto
  sodium
  pp_common)

include(GoogleTest)
# PRE_TEST: the test list is read when ctest runs (CMake 4.4's POST_BUILD discovery races; cmake/PpAmp.cmake).
gtest_discover_tests(pp_amp_integration_test DISCOVERY_MODE PRE_TEST)
