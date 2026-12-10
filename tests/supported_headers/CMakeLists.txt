# The supported headers stand alone (docs/HOST_API.md § The headers; v7.8), two ways:
# - each compiles alone: one translation unit per supported header that includes only it (built with the tests);
# - none reaches an internal header (ctest amp_supported_headers_stand_alone; check_stand_alone.cmake says how).
# The supported headers that hold internal members until v8's pimpl (HOST_API lists what each still needs):
set(PP_AMP_HEADERS_UNTIL_V8
  amp/L3/ChannelBridge.h
  amp/L3/ChannelSession.h
  amp/link/AmpDriver.h
  amp/link/AmpGuest.h
  amp/link/AmpRuntime.h
  amp/link/AmpStack.h
  amp/link/MeshRuntime.h
  amp/link/ProtocolPort.h)

set(_include_dir ${PP_AMP_SOURCE_ROOT}/include)
file(GLOB_RECURSE _headers RELATIVE ${_include_dir} CONFIGURE_DEPENDS ${_include_dir}/amp/*.h)
set(_tus)
foreach(_header IN LISTS _headers)
  file(STRINGS ${_include_dir}/${_header} _first LIMIT_COUNT 1)
  if(_first MATCHES "^// Internal to pp-cpp-amp")
    continue()
  endif()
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
  add_test(NAME amp_supported_headers_stand_alone
           COMMAND ${CMAKE_COMMAND} -DCXX=${CMAKE_CXX_COMPILER} "-DCXX_FLAGS=${_flags}" -DINCLUDE_DIR=${_include_dir}
                   "-DUNTIL_V8=${PP_AMP_HEADERS_UNTIL_V8}" -P ${CMAKE_CURRENT_SOURCE_DIR}/check_stand_alone.cmake)
endif()
