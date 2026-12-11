# A minimal project that adds pp-cpp-amp the documented way (docs/BUILD.md), after its own googletest, as a project
# outside pp would (pp-specs cpp-source-layout CS019). CI configures and builds it; with -DPP_AMP_BUILD_TESTS=ON it
# also checks that pp-cpp-amp's tests take this googletest instead of adding a second one.
#
#   cmake -S cmake/consumers/basic -B build-consumer [-DPP_CPP_AMP_DIR=<checkout>]

cmake_minimum_required(VERSION 3.24)
project(pp_amp_consumer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The consumer's own googletest, made available before pp-cpp-amp.
include(FetchContent)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_Declare(googletest GIT_REPOSITORY https://github.com/google/googletest.git GIT_TAG v1.14.0)
FetchContent_MakeAvailable(googletest)

get_filename_component(_default_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(PP_CPP_AMP_DIR "${_default_dir}" CACHE PATH "The pp-cpp-amp checkout to add")
add_subdirectory("${PP_CPP_AMP_DIR}" pp-cpp-amp)

if(TARGET pp_amp_link_test AND NOT PP_AMP_BUILD_TESTS)
  message(FATAL_ERROR "pp-cpp-amp added its tests inside another project's build")
endif()
if(TARGET pp-amp-lab-node AND NOT PP_AMP_BUILD_LAB)
  message(FATAL_ERROR "pp-cpp-amp added its lab inside another project's build")
endif()
foreach(_dep_test pp_common_test pp_crypto_test)
  if(TARGET ${_dep_test})
    message(FATAL_ERROR "a dependency of pp-cpp-amp added its tests (${_dep_test}) inside another project's build")
  endif()
endforeach()

add_executable(pp_amp_consumer main.cpp)
target_link_libraries(pp_amp_consumer PRIVATE pp_amp_link)
