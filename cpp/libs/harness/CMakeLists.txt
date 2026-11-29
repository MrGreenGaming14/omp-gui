find_package(CURL REQUIRED)
find_package(tomlplusplus REQUIRED)

add_library(loa_harness STATIC
  src/engine/account.cpp
  src/engine/catalog.cpp
  src/engine/engine.cpp
  src/engine/native.cpp
  src/engine/transport.cpp
  src/codex/codex.cpp
  src/codex/mapper.cpp
  src/codex/native.cpp
  src/claude/claude.cpp
  src/claude/mapper.cpp
  src/claude/native.cpp
  src/omp/omp.cpp
  src/omp/mapper.cpp
  src/omp/native/export.cpp
  src/omp/native/history.cpp
  src/omp/native/import.cpp
  src/omp/native/native.cpp
  src/omp/rpc/command.cpp
  src/omp/rpc/event.cpp
  src/omp/rpc/frames.cpp
  src/omp/rpc/inbound.cpp
  src/omp2/mapper.cpp
  src/omp2/omp2.cpp
  src/omp2/wire.cpp
  src/opencode/event.cpp
  src/opencode/mapper.cpp
  src/opencode/native.cpp
  src/opencode/opencode.cpp
  src/acp/acp.cpp
  src/acp/host.cpp
  src/acp/mapper.cpp)
add_library(loa::harness ALIAS loa_harness)
target_include_directories(loa_harness PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_harness PUBLIC loa::contracts loa::core loa::runtime PRIVATE loa::settings CURL::libcurl tomlplusplus::tomlplusplus)

# Shared test fixture (scripted dialect), also linked by other modules' tests.
add_library(loa_harness_testing INTERFACE)
add_library(loa::harness_testing ALIAS loa_harness_testing)
target_link_libraries(loa_harness_testing INTERFACE loa::harness)

loa_add_test(harness SOURCES tests/harness_test.cpp tests/replay_test.cpp LINK loa::harness tomlplusplus::tomlplusplus)
target_compile_definitions(loa_harness_tests PRIVATE LOA_HARNESS_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
