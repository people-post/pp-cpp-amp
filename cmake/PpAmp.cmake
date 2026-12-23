# Helpers for pp-cpp-amp libraries and layer unit tests.

# Amp's headers have two roots (docs/HOST_API.md § The headers): include/ holds the supported and testing headers, a
# consumer's include path and the install; src/internal/ holds the internal ones (the same `amp/...` paths), on the
# include path of Amp's own targets and tests only. A consumer's `#include "amp/link/PeerLinkManager.h"` finds nothing.
set(PP_AMP_INTERNAL_INCLUDE_DIR "${PP_AMP_SOURCE_ROOT}/src/internal")

function(pp_amp_add_library target)
  add_library(${target} STATIC ${ARGN})
  target_include_directories(${target} PUBLIC
    $<BUILD_INTERFACE:${PP_AMP_SOURCE_ROOT}/include>
    $<BUILD_INTERFACE:${PP_AMP_GENERATED_INCLUDE_DIR}>
    $<INSTALL_INTERFACE:include>)
  target_include_directories(${target} PRIVATE ${PP_AMP_INTERNAL_INCLUDE_DIR})
  target_link_libraries(${target} PUBLIC pp_common)
  if(MSVC)
    target_compile_definitions(${target} PUBLIC NOMINMAX)
  endif()
endfunction()

function(pp_amp_add_layer_tests lib_target test_target)
  cmake_parse_arguments(ARG "" "" "EXTRA_SOURCES;LINK_LIBS" ${ARGN})
  if(NOT PP_AMP_BUILD_TESTS)
    return()
  endif()

  file(GLOB _test_sources CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp")
  if(NOT _test_sources)
    return()
  endif()

  add_executable(${test_target} ${_test_sources} ${ARG_EXTRA_SOURCES})
  # White-box tests of internal classes: the private include root too.
  target_include_directories(${test_target} PRIVATE
    ${PP_AMP_SOURCE_ROOT}/include
    ${PP_AMP_INTERNAL_INCLUDE_DIR}
    ${PP_AMP_SOURCE_ROOT}/tests
    ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(${test_target} PRIVATE
    GTest::gtest
    GTest::gtest_main
    ${lib_target}
    pp_common
    ${ARG_LINK_LIBS})
  include(GoogleTest)
  # PRE_TEST: the test list is read when ctest runs, not after each build. CMake 4.4's POST_BUILD discovery drops
  # TEST_TARGET, so every test binary in a folder writes one file and parallel builds race on it.
  gtest_discover_tests(${test_target} DISCOVERY_MODE PRE_TEST)
endfunction()
