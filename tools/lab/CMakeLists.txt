# Amp's lab node (tools/lab/README.md). Built with PP_AMP_BUILD_LAB; the lab's container runs it in network namespaces.
add_executable(pp-amp-lab-node AmpLabNode.cpp)
target_link_libraries(pp-amp-lab-node PRIVATE pp_amp_link)
