# C++/Rust interop suite: opt-in with -DLOA_INTEROP=ON. The Rust side is the
# cargo package in rust/; cpp/tests/interop/run.sh builds both and runs them.
option(LOA_INTEROP "Build loa_interop_tests (needs the Rust helper from cpp/tests/interop/rust)" OFF)
if(NOT LOA_INTEROP)
  return()
endif()
set(LOA_INTEROP_RUST "" CACHE FILEPATH "The loa-interop binary built from cpp/tests/interop/rust")
set(LOA_IROH_RELAY "" CACHE FILEPATH "An iroh-relay 1.5 server binary (feature server) for the relay checks")

find_package(SQLite3 REQUIRED)

# The C++ MCP server the Rust client is pointed at.
add_executable(loa_interop_mcp_server mcp_server.cpp)
target_link_libraries(loa_interop_mcp_server PRIVATE loa::mcp loa::contracts loa::runtime)

loa_add_test(interop SOURCES files_test.cpp mcp_test.cpp peer_test.cpp quic_test.cpp
  LINK loa::bus loa::core loa::mcp loa::p2p loa::remote loa::runtime loa::settings loa::trust SQLite::SQLite3)
add_dependencies(loa_interop_tests loa_interop_mcp_server)
target_compile_definitions(loa_interop_tests PRIVATE LOA_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/tests/golden"
  LOA_INTEROP_MCP_SERVER="$<TARGET_FILE:loa_interop_mcp_server>")
# Only `run.sh` (or an explicit LOA_INTEROP_RUST) makes it runnable; label it so `ctest -LE interop` skips it.
set_tests_properties(loa_interop_tests PROPERTIES LABELS interop
  ENVIRONMENT "LOA_INTEROP_RUST=${LOA_INTEROP_RUST};LOA_IROH_RELAY=${LOA_IROH_RELAY}")
