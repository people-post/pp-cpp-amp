# pp-cpp-common and pp-cpp-crypto at the pins in cmake/PpPins.cmake, or local checkouts (PP_CPP_<NAME>_SOURCE_DIR,
# PP_SIBLINGS_DIR). A build that already has pp_common / pp_crypto keeps its own, and a build that pinned them first
# keeps its tags (pp-specs cpp-source-layout CS016). There is no implicit sibling fallback: ../<repo> is another
# project's root when this repository is nested, and a stale checkout must not build silently.

# By path: a consumer's own PpPins on the module path is not this one.
include("${PP_AMP_SOURCE_ROOT}/cmake/PpPins.cmake")

if(NOT TARGET pp_common)
  pp_pin_make_available(pp-cpp-common)
endif()
if(NOT TARGET pp_crypto)
  pp_pin_make_available(pp-cpp-crypto)
endif()

if(NOT TARGET pp_common)
  message(FATAL_ERROR "pp-cpp-amp requires target pp_common")
endif()
if(NOT TARGET pp_crypto OR NOT TARGET sodium)
  message(FATAL_ERROR "pp-cpp-amp requires pp_crypto and sodium")
endif()
