# ngtcp2 1.26 (static, GnuTLS crypto backend) and system GnuTLS (pkg-config `gnutls`, apt libgnutls28-dev).
# Provides `loa::ngtcp2` (ngtcp2 + ngtcp2_crypto_gnutls) and `loa::gnutls`.
include_guard(GLOBAL)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LOA_GNUTLS REQUIRED IMPORTED_TARGET GLOBAL gnutls>=3.7.2)
add_library(loa::gnutls ALIAS PkgConfig::LOA_GNUTLS)

include(FetchContent)
FetchContent_Declare(loa_ngtcp2
  URL https://github.com/ngtcp2/ngtcp2/releases/download/v1.26.0/ngtcp2-1.26.0.tar.xz
  URL_HASH SHA256=7804aa0fa1c39942ba322a90805824c37231f7675b08d0c3cc4332858a7b085e
  EXCLUDE_FROM_ALL
  SYSTEM)

# ngtcp2's CMakeLists writes CMAKE_BUILD_TYPE to the cache when it is empty and
# registers its own tests; configure it in a function scope with both pinned so
# neither leaks into the rest of the build.
function(loa_fetch_ngtcp2)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
  endif()
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  set(CMAKE_POLICY_DEFAULT_CMP0127 NEW)
  set(BUILD_TESTING OFF)
  set(ENABLE_LIB_ONLY ON)
  set(ENABLE_SHARED_LIB OFF)
  set(ENABLE_STATIC_LIB ON)
  set(ENABLE_GNUTLS ON)
  set(ENABLE_OPENSSL OFF)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  FetchContent_MakeAvailable(loa_ngtcp2)
endfunction()
loa_fetch_ngtcp2()

add_library(loa_ngtcp2 INTERFACE)
add_library(loa::ngtcp2 ALIAS loa_ngtcp2)
target_link_libraries(loa_ngtcp2 INTERFACE ngtcp2_crypto_gnutls_static ngtcp2_static loa::gnutls)
