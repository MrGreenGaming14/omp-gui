# loa::p2p — the peer node: QUIC (ngtcp2 + GnuTLS) with an iroh relay (libwebsockets), TCP+TLS fallback, discovery, protocols.
include(FetchContent)
include(LoaNgtcp2)

# mjansson/mdns: one header of static functions, included by src/discovery.cpp only.
FetchContent_Declare(loa_mdns
  URL https://github.com/mjansson/mdns/archive/refs/tags/1.4.3.tar.gz
  URL_HASH SHA256=be1fd8e35599cb7de179decbd0633c121d11a2dcb9cc193ff5c590bd0d480483)
FetchContent_GetProperties(loa_mdns)
if(NOT loa_mdns_POPULATED)
  FetchContent_Populate(loa_mdns)
endif()

# Official BLAKE3 C implementation (portable + SIMD dispatch) for the iroh relay handshake.
FetchContent_Declare(loa_blake3
  URL https://github.com/BLAKE3-team/BLAKE3/archive/refs/tags/1.5.4.tar.gz
  URL_HASH SHA256=ddd24f26a31d23373e63d9be2e723263ac46c8b6d49902ab08024b573fd2a416
  SOURCE_SUBDIR c)
FetchContent_MakeAvailable(loa_blake3)


find_package(PkgConfig REQUIRED)
pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)

add_library(loa_p2p STATIC src/discovery.cpp src/node.cpp src/peers.cpp src/protocols.cpp src/quic.cpp
  src/relay.cpp src/session.cpp src/transport.cpp)
add_library(loa::p2p ALIAS loa_p2p)
target_include_directories(loa_p2p PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
loa_proto(loa_p2p proto/p2p.proto)
set_source_files_properties(src/discovery.cpp PROPERTIES INCLUDE_DIRECTORIES "${loa_mdns_SOURCE_DIR}")
target_link_libraries(loa_p2p PUBLIC loa::runtime loa::trust loa::core loa::bus
  PRIVATE loa::runtime_sqlite loa::ngtcp2 BLAKE3::blake3 PkgConfig::LWS)

loa_add_test(p2p SOURCES tests/p2p_test.cpp tests/protocols_test.cpp LINK loa::p2p loa::bus loa::core)
target_include_directories(loa_p2p_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(loa_p2p_tests PRIVATE loa::ngtcp2)
