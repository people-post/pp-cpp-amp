# Which internal headers each supported header reaches (docs/HOST_API.md § The headers; v7.8).
#
#   cmake -DCXX=<compiler> [-DCXX_FLAGS=<flags>] -DINCLUDE_DIR=<repo>/include "-DUNTIL_V8=<header;...>" \
#         -P check_stand_alone.cmake
#
# An internal header is one whose first line says "Internal to pp-cpp-amp" (every one does); every other header under
# include/amp is supported, and must reach no internal header, but the ones in UNTIL_V8 (they hold internal members
# until v8's pimpl). The compiler says what a header includes (-MM, with -MG so pp-cpp-common, pp-cpp-crypto and
# libsodium need not be on the path: a header not found is listed, not followed, and none of them includes Amp's), so
# a conditional or a transitive include counts as the build sees it. Fails when a supported header reaches an internal
# one, or when one in UNTIL_V8 no longer does (drop it from the list: the list stays what v8 has left to do).

if(NOT CXX OR NOT INCLUDE_DIR)
  message(FATAL_ERROR "usage: cmake -DCXX=<compiler> -DINCLUDE_DIR=<include> [-DUNTIL_V8=<headers>] -P ${CMAKE_SCRIPT_MODE_FILE}")
endif()

file(REAL_PATH "${INCLUDE_DIR}" include_dir)
file(GLOB_RECURSE headers RELATIVE "${include_dir}" "${include_dir}/amp/*.h")
list(SORT headers)

function(is_internal header out)
  file(STRINGS "${include_dir}/${header}" first LIMIT_COUNT 1)
  if(first MATCHES "^// Internal to pp-cpp-amp")
    set(${out} TRUE PARENT_SCOPE)
  else()
    set(${out} FALSE PARENT_SCOPE)
  endif()
endfunction()

# The internal headers `header` reaches, as the compiler follows its includes.
function(internal_reached header out)
  execute_process(
    COMMAND "${CXX}" ${CXX_FLAGS} -std=c++20 -x c++ -MM -MG "-I${include_dir}" "${include_dir}/${header}"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE deps
    ERROR_VARIABLE err)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "${CXX} -MM ${header} failed (${rc}):\n${err}")
  endif()
  string(REPLACE "\\\n" " " deps "${deps}")
  string(REGEX REPLACE "^[^:]*:" "" deps "${deps}")
  string(REGEX REPLACE "[ \t\r\n]+" ";" deps "${deps}")
  set(reached)
  foreach(dep IN LISTS deps)
    if(dep STREQUAL "")
      continue()
    endif()
    cmake_path(ABSOLUTE_PATH dep BASE_DIRECTORY "${include_dir}" NORMALIZE OUTPUT_VARIABLE abs)
    cmake_path(IS_PREFIX include_dir "${abs}" NORMALIZE under)
    if(NOT under OR NOT EXISTS "${abs}")
      continue()
    endif()
    file(RELATIVE_PATH rel "${include_dir}" "${abs}")
    if(rel STREQUAL header)
      continue()
    endif()
    is_internal("${rel}" internal)
    if(internal)
      list(APPEND reached "${rel}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES reached)
  list(SORT reached)
  set(${out} "${reached}" PARENT_SCOPE)
endfunction()

set(failures)
set(checked 0)
foreach(header IN LISTS headers)
  is_internal("${header}" internal)
  if(internal)
    continue()
  endif()
  internal_reached("${header}" reached)
  if(header IN_LIST UNTIL_V8)
    if(reached)
      list(JOIN reached ", " reached_text)
      message(STATUS "until v8's pimpl: ${header} reaches ${reached_text}")
    else()
      list(APPEND failures "${header} stands alone now: drop it from the until-v8 list (tests/supported_headers)")
    endif()
    continue()
  endif()
  math(EXPR checked "${checked} + 1")
  if(reached)
    list(JOIN reached ", " reached_text)
    list(APPEND failures "${header} is supported but reaches internal headers: ${reached_text}")
  endif()
endforeach()

foreach(header IN LISTS UNTIL_V8)
  if(NOT header IN_LIST headers)
    list(APPEND failures "${header} (until-v8 list) is not a header under ${include_dir}")
  endif()
endforeach()

if(failures)
  list(JOIN failures "\n  " failures_text)
  message(FATAL_ERROR "Supported headers:\n  ${failures_text}")
endif()
message(STATUS "${checked} supported headers stand alone (no internal header reachable)")
