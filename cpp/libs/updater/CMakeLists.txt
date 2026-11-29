find_package(CURL REQUIRED)
find_package(LibArchive REQUIRED)
find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
find_library(LOA_CPP_HTTPLIB_LIBRARY NAMES cpp-httplib REQUIRED)

add_library(loa_updater STATIC
  src/gates.cpp
  src/net.cpp
  src/stage.cpp
  src/updater.cpp)
add_library(loa::updater ALIAS loa_updater)
target_include_directories(loa_updater PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(loa_updater PUBLIC loa::settings loa::runtime PRIVATE CURL::libcurl LibArchive::LibArchive OpenSSL::Crypto)

loa_add_test(updater SOURCES tests/updater_test.cpp
  LINK loa::updater LibArchive::LibArchive OpenSSL::Crypto "${LOA_CPP_HTTPLIB_LIBRARY}")
