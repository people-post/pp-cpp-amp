# Amp's headers (docs/HOST_API.md § The headers; v8): the supported and testing ones under include/ stand alone, and no
# internal one (src/internal/) is on a consumer's include path. Two ways:
# - each supported header compiles alone: one translation unit per header that includes only it, built with a
#   consumer's include path (it links pp_amp_link and nothing else, so Amp's private include root is not on it);
# - ctest amp_supported_headers_stand_alone (check_stand_alone.cmake says what it checks).

set(_include_dir ${PP_AMP_SOURCE_ROOT}/include)
file(GLOB_RECURSE _headers RELATIVE ${_include_dir} CONFIGURE_DEPENDS ${_include_dir}/amp/*.h)
set(_tus)
foreach(_header IN LISTS _headers)
  string(MAKE_C_IDENTIFIER ${_header} _name)
  set(_tu ${CMAKE_CURRENT_BINARY_DIR}/alone/${_name}.cpp)
  # Twice: `#pragma once` holds, and nothing before it is needed.
  file(CONFIGURE OUTPUT ${_tu} CONTENT "#include \"${_header}\"\n#include \"${_header}\"\n")
  list(APPEND _tus ${_tu})
endforeach()

add_library(pp_amp_supported_headers_alone OBJECT ${_tus})
target_link_libraries(pp_amp_supported_headers_alone PRIVATE pp_amp_link)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
  set(_flags)
  if(APPLE AND CMAKE_OSX_SYSROOT)
    set(_flags -isysroot ${CMAKE_OSX_SYSROOT})
  endif()
  # What a consumer's include path gets from Amp: every Amp library's interface include directories.
  set(_consumer_dirs)
  foreach(_lib pp_amp_link pp_amp_l3 pp_amp_l2 pp_amp_l1)
    list(APPEND _consumer_dirs "$<JOIN:$<TARGET_PROPERTY:${_lib},INTERFACE_INCLUDE_DIRECTORIES>,|>")
  endforeach()
  list(JOIN _consumer_dirs "|" _consumer_dirs)
  add_test(NAME amp_supported_headers_stand_alone
           COMMAND ${CMAKE_COMMAND} -DCXX=${CMAKE_CXX_COMPILER} "-DCXX_FLAGS=${_flags}" -DINCLUDE_DIR=${_include_dir}
                   -DINTERNAL_DIR=${PP_AMP_INTERNAL_INCLUDE_DIR} "-DCONSUMER_INCLUDE_DIRS=${_consumer_dirs}"
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/check_stand_alone.cmake)
endif()
