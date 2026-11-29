#!/usr/bin/env bash
# Builds the spike's deps without root: GnuTLS headers from the Ubuntu .deb, ngtcp2 1.26 static with GnuTLS.
set -euo pipefail
S=${SPIKE_PREFIX:-$HOME/.cache/loa/quic-spike}
mkdir -p "$S/debs" && cd "$S/debs"
apt-get download libgnutls28-dev
for f in *.deb; do dpkg-deb -x "$f" ../sysroot; done
ln -sf /usr/lib/x86_64-linux-gnu/libgnutls.so.30 "$S/sysroot/usr/lib/x86_64-linux-gnu/libgnutls.so"
cd "$S"
[ -d ngtcp2-src ] || git clone --depth 1 -b v1.26.0 https://github.com/ngtcp2/ngtcp2 ngtcp2-src
G=$S/sysroot/usr
cmake -S ngtcp2-src -B ngtcp2-src/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_GNUTLS=ON -DENABLE_OPENSSL=OFF \
  -DENABLE_LIB_ONLY=ON -DENABLE_SHARED_LIB=OFF -DENABLE_STATIC_LIB=ON -DGNUTLS_INCLUDE_DIR=$G/include \
  -DGNUTLS_LIBRARY=$G/lib/x86_64-linux-gnu/libgnutls.so -DCMAKE_INSTALL_PREFIX="$S/prefix"
cmake --build ngtcp2-src/build -j2 && cmake --install ngtcp2-src/build
