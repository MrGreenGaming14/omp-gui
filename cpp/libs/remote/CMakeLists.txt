find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LOA_REMOTE_LIBSSH REQUIRED IMPORTED_TARGET libssh)

# Transport is libssh with ssh-agent authentication only: no code here may call a libssh function
# that loads private key material; `loa_remote_tests` greps the sources for them.
add_library(loa_remote STATIC src/audit.cpp src/hosts.cpp src/service.cpp src/ssh.cpp)
add_library(loa::remote ALIAS loa_remote)
target_include_directories(loa_remote PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_remote
  PUBLIC loa::contracts loa::settings loa::runtime
  PRIVATE loa::core loa::mcp loa::runtime_sqlite PkgConfig::LOA_REMOTE_LIBSSH OpenSSL::Crypto)

# The SSH tests run OpenSSH `sshd` and `ssh-agent` on loopback (see tests/fixture.hpp).
loa_add_test(remote
  SOURCES tests/hosts_test.cpp tests/ssh_test.cpp
  LINK loa::remote loa::runtime)
target_compile_definitions(loa_remote_tests PRIVATE LOA_REMOTE_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/src")
