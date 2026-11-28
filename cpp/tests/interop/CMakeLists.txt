# C++/Rust interop suite: opt-in with -DLOA_INTEROP=ON. The Rust side is the
# cargo package in rust/; cpp/tests/interop/run.sh builds both and runs them.
option(LOA_INTEROP "Build loa_interop_tests (needs the Rust helper from cpp/tests/interop/rust)" OFF)
if(NOT LOA_INTEROP)
  return()
endif()
set(LOA_INTEROP_RUST "" CACHE FILEPATH "The loa-interop binary built from cpp/tests/interop/rust")

find_package(SQLite3 REQUIRED)

loa_add_test(interop SOURCES files_test.cpp peer_test.cpp
  LINK loa::bus loa::core loa::p2p loa::remote loa::runtime loa::settings loa::trust SQLite::SQLite3)
target_compile_definitions(loa_interop_tests PRIVATE LOA_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/tests/golden")
# Only `run.sh` (or an explicit LOA_INTEROP_RUST) makes it runnable; label it so `ctest -LE interop` skips it.
set_tests_properties(loa_interop_tests PROPERTIES LABELS interop ENVIRONMENT "LOA_INTEROP_RUST=${LOA_INTEROP_RUST}")
