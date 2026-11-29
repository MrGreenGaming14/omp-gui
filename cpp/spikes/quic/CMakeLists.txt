# Standalone QUIC spike (not part of the main cpp/ build).
#   cmake -S cpp/spikes/quic -B build-quic -G Ninja -DSPIKE_PREFIX=$HOME/.cache/loa/quic-spike
# SPIKE_PREFIX holds: prefix/ (ngtcp2 1.26 static, built with ENABLE_GNUTLS) and sysroot/ (libgnutls28-dev
# headers extracted from the Ubuntu .deb; links against the system libgnutls.so.30). See build-deps.sh.
cmake_minimum_required(VERSION 3.25)
project(quic_spike CXX)
set(CMAKE_CXX_STANDARD 23)
set(SPIKE_PREFIX "$ENV{HOME}/.cache/loa/quic-spike" CACHE PATH "deps prefix")
find_package(OpenSSL REQUIRED Crypto)

add_executable(quic-spike-cpp cpp-peer/peer.cpp)
target_include_directories(quic-spike-cpp PRIVATE ${SPIKE_PREFIX}/prefix/include ${SPIKE_PREFIX}/sysroot/usr/include)
target_link_libraries(quic-spike-cpp PRIVATE
  ${SPIKE_PREFIX}/prefix/lib/libngtcp2_crypto_gnutls.a
  ${SPIKE_PREFIX}/prefix/lib/libngtcp2.a
  /usr/lib/x86_64-linux-gnu/libgnutls.so.30
  OpenSSL::Crypto)
