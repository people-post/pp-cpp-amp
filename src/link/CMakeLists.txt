  pp_amp_add_library(pp_amp_link
  AdpMultiaddr.cpp
  AmpDriver.cpp
  DriverThread.cpp
  ProtocolPort.cpp
  RequestServer.cpp
  AmpGuest.cpp
  AmpAdpCarrier.cpp
  CarrierLane.cpp
  DialBook.cpp
  HostResolver.cpp
  DualDialElector.cpp
  LinkFaults.cpp
  LinkTable.cpp
  EndpointPump.cpp
  AmpRuntime.cpp
  RuntimeCore.cpp
  AmpStack.cpp
  MshAdpHandshake.cpp
  PeerId.cpp
  PeerLink.cpp
  PeerLinkConfig.cpp
  PeerLinkManager.cpp
  Types.cpp)

target_link_libraries(pp_amp_link PUBLIC pp_amp_l3 pp_amp_l2 pp_amp_l1 pp_crypto sodium)

if(PP_AMP_BUILD_TESTS)
  add_subdirectory(tests)
endif()
