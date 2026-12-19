cmake_minimum_required(VERSION 3.24)
project(pp-cpp-amp VERSION 9.11.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Tests and the lab are this repository's own CI's: on when it is the top-level project, off inside another project's
# build (pp-specs cpp-source-layout CS014).
option(PP_AMP_BUILD_TESTS "Build pp-cpp-amp unit and integration tests" ${PROJECT_IS_TOP_LEVEL})
option(PP_AMP_BUILD_LAB "Build the lab node (tools/lab: Amp's lab)" ${PROJECT_IS_TOP_LEVEL})

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
set(PP_AMP_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PpAmp.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PpAmpDeps.cmake")

if(PP_AMP_BUILD_TESTS)
  enable_testing()
  # googletest is pp-cpp-third-party's (CS020); a build that already has one keeps it (CS015).
  if(NOT TARGET GTest::gtest)
    pp_pin_make_available(pp-cpp-third-party)
  endif()
endif()

add_subdirectory(src)
if(PP_AMP_BUILD_LAB)
  add_subdirectory(tools/lab)
endif()

if(PP_AMP_BUILD_TESTS)
  add_subdirectory(tests)
endif()

include(GNUInstallDirs)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
