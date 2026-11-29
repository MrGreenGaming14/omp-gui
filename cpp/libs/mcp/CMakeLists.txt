find_package(tomlplusplus REQUIRED)
find_package(CURL REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LOA_MCP_HTTPLIB REQUIRED IMPORTED_TARGET cpp-httplib)

add_library(loa_mcp STATIC src/bridge.cpp src/client.cpp src/server.cpp src/spec.cpp)
add_library(loa::mcp ALIAS loa_mcp)
target_include_directories(loa_mcp PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_mcp
  PUBLIC loa::contracts loa::settings loa::runtime
  PRIVATE loa::core loa::harness tomlplusplus::tomlplusplus CURL::libcurl PkgConfig::LOA_MCP_HTTPLIB)

# The fixture tools served over stdio, for the client tests.
add_executable(loa_mcp_fake_server tests/fake_server.cpp)
set_target_properties(loa_mcp_fake_server PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(loa_mcp_fake_server PRIVATE loa::mcp)

loa_add_test(mcp
  SOURCES tests/spec_test.cpp tests/client_test.cpp tests/server_test.cpp
  LINK loa::mcp)
add_dependencies(loa_mcp_tests loa_mcp_fake_server)
target_compile_definitions(loa_mcp_tests PRIVATE LOA_MCP_FAKE_SERVER="$<TARGET_FILE:loa_mcp_fake_server>")
