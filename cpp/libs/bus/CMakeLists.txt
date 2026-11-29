find_package(ZLIB REQUIRED)

add_library(loa_bus STATIC src/bus.cpp src/journal.cpp)
add_library(loa::bus ALIAS loa_bus)
loa_proto(loa_bus proto/bus.proto)
target_include_directories(loa_bus PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_bus PUBLIC loa::core PRIVATE ZLIB::ZLIB)
# Discovery visits bus before core, so the core option may not be cached yet.
if(NOT DEFINED LOA_CORE_TESTKIT OR LOA_CORE_TESTKIT)
  loa_add_test(bus SOURCES tests/bus_test.cpp LINK loa::bus loa::core_testkit)
endif()
