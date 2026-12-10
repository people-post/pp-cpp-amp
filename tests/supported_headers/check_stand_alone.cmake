# Amp's two header roots (docs/HOST_API.md § The headers; v8):
#
#   cmake -DCXX=<compiler> [-DCXX_FLAGS=<flags>] -DINCLUDE_DIR=<repo>/include -DINTERNAL_DIR=<repo>/src/internal \
#         "-DCONSUMER_INCLUDE_DIRS=<dir>|<dir>..." -P check_stand_alone.cmake
#
# INCLUDE_DIR holds the supported and testing headers (installed; a consumer's include path), INTERNAL_DIR the internal
# ones (each one's first line says "Internal to pp-cpp-amp"; on Amp's own include path only). It fails when:
# - a header under INCLUDE_DIR is marked internal, or one under INTERNAL_DIR is not;
# - a supported header reaches an Amp header outside INCLUDE_DIR: the compiler says what it includes (-MM, with -MG so
#   pp-cpp-common, pp-cpp-crypto and libsodium need not be on the path: a header not found is listed, not followed, and
#   none of them includes Amp's), with INCLUDE_DIR alone on the path, so an `amp/...` header it names that is not
#   under INCLUDE_DIR is one a consumer cannot reach — a conditional or a transitive include counts as the build sees
#   it;
# - an internal header is reachable from a consumer's include path: CONSUMER_INCLUDE_DIRS (every Amp library's
#   interface include directories) holds a file at its path, or is the internal root.
# The supported headers also compile alone with a consumer's include path (tests/supported_headers/CMakeLists.txt).

if(NOT CXX OR NOT INCLUDE_DIR OR NOT INTERNAL_DIR OR NOT CONSUMER_INCLUDE_DIRS)
  message(FATAL_ERROR "usage: cmake -DCXX=<compiler> -DINCLUDE_DIR=<include> -DINTERNAL_DIR=<src/internal> "
                      "-DCONSUMER_INCLUDE_DIRS=<dir>|... -P ${CMAKE_SCRIPT_MODE_FILE}")
endif()

file(REAL_PATH "${INCLUDE_DIR}" include_dir)
file(REAL_PATH "${INTERNAL_DIR}" internal_dir)
string(REPLACE "|" ";" consumer_dirs "${CONSUMER_INCLUDE_DIRS}")
list(REMOVE_DUPLICATES consumer_dirs)

function(is_internal path out)
  file(STRINGS "${path}" first LIMIT_COUNT 1)
  if(first MATCHES "^// Internal to pp-cpp-amp")
    set(${out} TRUE PARENT_SCOPE)
  else()
    set(${out} FALSE PARENT_SCOPE)
  endif()
endfunction()

# The `amp/...` headers `header` reaches (as the compiler follows them from INCLUDE_DIR) that are not under it.
function(unreachable_amp_headers header out)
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
  set(missing)
  foreach(dep IN LISTS deps)
    if(dep MATCHES "^amp/")
      # -MG lists a header it did not find as spelled: not under INCLUDE_DIR.
      if(NOT EXISTS "${include_dir}/${dep}")
        list(APPEND missing "${dep}")
      endif()
    endif()
  endforeach()
  list(REMOVE_DUPLICATES missing)
  list(SORT missing)
  set(${out} "${missing}" PARENT_SCOPE)
endfunction()

set(failures)

file(GLOB_RECURSE headers RELATIVE "${include_dir}" "${include_dir}/amp/*.h")
list(SORT headers)
set(checked 0)
foreach(header IN LISTS headers)
  is_internal("${include_dir}/${header}" internal)
  if(internal)
    list(APPEND failures "${header} is marked internal but is under ${include_dir} (installed): move it to ${internal_dir}")
    continue()
  endif()
  unreachable_amp_headers("${header}" missing)
  if(missing)
    list(JOIN missing ", " missing_text)
    list(APPEND failures "${header} is supported but reaches headers a consumer cannot: ${missing_text}")
  endif()
  math(EXPR checked "${checked} + 1")
endforeach()

file(GLOB_RECURSE internals RELATIVE "${internal_dir}" "${internal_dir}/amp/*.h")
list(SORT internals)
list(LENGTH internals internal_count)
foreach(header IN LISTS internals)
  is_internal("${internal_dir}/${header}" internal)
  if(NOT internal)
    list(APPEND failures "${header} is under ${internal_dir} but its first line does not mark it internal")
  endif()
  if(EXISTS "${include_dir}/${header}")
    list(APPEND failures "${header} is both internal and under ${include_dir}")
  endif()
endforeach()

foreach(dir IN LISTS consumer_dirs)
  if(dir STREQUAL "")
    continue()
  endif()
  file(REAL_PATH "${dir}" real_dir)
  cmake_path(IS_PREFIX real_dir "${internal_dir}" NORMALIZE holds_internal)
  cmake_path(IS_PREFIX internal_dir "${real_dir}" NORMALIZE inside_internal)
  if(holds_internal OR inside_internal)
    list(APPEND failures "a consumer's include path has ${dir}: the internal headers are reachable from it")
    continue()
  endif()
  foreach(header IN LISTS internals)
    if(EXISTS "${real_dir}/${header}")
      list(APPEND failures "internal ${header} is reachable from a consumer's include path (${dir})")
    endif()
  endforeach()
endforeach()

if(failures)
  list(JOIN failures "\n  " failures_text)
  message(FATAL_ERROR "Amp's headers:\n  ${failures_text}")
endif()
list(JOIN consumer_dirs ", " consumer_text)
message(STATUS "${checked} supported and testing headers stand alone; ${internal_count} internal headers, none on a "
               "consumer's include path (${consumer_text})")
