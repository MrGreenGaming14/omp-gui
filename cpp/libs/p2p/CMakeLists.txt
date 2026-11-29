# loa::p2p — wire codec, transports (native QUIC on ngtcp2 + GnuTLS, iroh-compatible; iroh relay client), discovery.
include(FetchContent)
include(LoaNgtcp2)

# mjansson/mdns: one header of static functions, included by src/discovery/mdns.cpp only.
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

find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto SSL)
find_package(SQLite3 REQUIRED)

add_library(loa_p2p STATIC
  src/auth.cpp
  src/discovery/discovery.cpp
  src/discovery/mdns.cpp
  src/discovery/tailnet.cpp
  src/node.cpp
  src/peers_db.cpp
  src/protocols/control.cpp
  src/protocols/extra.cpp
  src/protocols/folder.cpp
  src/protocols/host.cpp
  src/protocols/projection.cpp
  src/protocols/session.cpp
  src/quic.cpp
  src/quic/conn.cpp
  src/quic/engine.cpp
  src/quic/relay.cpp
  src/sessions.cpp
  src/tcp.cpp
  src/transport.cpp
  src/wire.cpp
  src/yamux.cpp)
add_library(loa::p2p ALIAS loa_p2p)
target_include_directories(loa_p2p PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include" PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
set_source_files_properties(src/discovery/mdns.cpp PROPERTIES INCLUDE_DIRECTORIES "${loa_mdns_SOURCE_DIR}")
target_link_libraries(loa_p2p PUBLIC loa::runtime loa::trust loa::core loa::bus loa::settings PRIVATE loa::runtime_sqlite loa::ngtcp2 BLAKE3::blake3 OpenSSL::SSL OpenSSL::Crypto SQLite::SQLite3)

loa_add_test(p2p SOURCES tests/discovery.cpp tests/mdns_format_golden.cpp tests/node.cpp tests/protocols.cpp tests/projection.cpp
  tests/quic.cpp tests/tcp.cpp tests/transport.cpp tests/two_nodes.cpp
  tests/wire.cpp tests/yamux.cpp
  LINK loa::p2p loa::bus loa::core loa::session OpenSSL::SSL OpenSSL::Crypto SQLite::SQLite3)
target_compile_definitions(loa_p2p_tests PRIVATE LOA_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/tests/golden")
# tests/quic.cpp checks the relay codec and BLAKE3 in src/quic/.
target_include_directories(loa_p2p_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

# Loopback echo latency/throughput over the QUIC transport (not a test; see docs/cpp-port/PARITY.md).
add_executable(loa_p2p_quic_bench tests/quic_bench.cpp)
target_link_libraries(loa_p2p_quic_bench PRIVATE loa::p2p loa::trust)
