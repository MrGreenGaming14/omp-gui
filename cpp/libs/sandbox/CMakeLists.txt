option(LOA_SANDBOX_VM "Build the Firecracker and qemu sandbox providers" ON)
option(LOA_SANDBOX_OVNFS "Build the ovnfs isolated checkout backend" OFF)

find_package(LibArchive REQUIRED)

add_library(loa_sandbox STATIC src/proto.cpp src/provider.cpp src/sandbox.cpp src/ssh_config.cpp src/sync.cpp)
add_library(loa::sandbox ALIAS loa_sandbox)
target_include_directories(loa_sandbox PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_sandbox PUBLIC loa::contracts loa::core loa::runtime PRIVATE loa::harness LibArchive::LibArchive)
if(LOA_SANDBOX_VM)
  target_compile_definitions(loa_sandbox PRIVATE LOA_SANDBOX_VM)
endif()
if(LOA_SANDBOX_OVNFS)
  target_compile_definitions(loa_sandbox PRIVATE LOA_SANDBOX_OVNFS)
endif()

# The exec stub: speaks the wire on stdin/stdout; needs only the codec and runtime::Process.
add_executable(loa-sandbox-stub stub/main.cpp src/proto.cpp)
target_include_directories(loa-sandbox-stub PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa-sandbox-stub PRIVATE loa::contracts loa::runtime)
# Beside loa-qt, where `find_stub` looks for it.
set_target_properties(loa-sandbox-stub PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/app")

loa_add_test(sandbox
  SOURCES tests/stub_test.cpp tests/workspace_test.cpp
  LINK loa::sandbox)
add_dependencies(loa_sandbox_tests loa-sandbox-stub)
target_compile_definitions(loa_sandbox_tests PRIVATE LOA_SANDBOX_STUB_PATH="$<TARGET_FILE:loa-sandbox-stub>")
