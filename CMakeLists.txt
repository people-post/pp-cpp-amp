cmake_minimum_required(VERSION 3.24)
project(pp-cpp-amp VERSION 7.8.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PP_AMP_BUILD_TESTS "Build pp-cpp-amp unit and integration tests" OFF)
option(PP_AMP_BUILD_LAB "Build the lab node (tools/lab: Amp's lab)" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
set(PP_AMP_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PpAmp.cmake")
include(PpAmpDeps)

if(PP_AMP_BUILD_TESTS)
  enable_testing()
  include(FetchContent)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.14.0
  )
  FetchContent_MakeAvailable(googletest)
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
