#!/usr/bin/env bash
# Builds the Rust helper (path-depending on the Rust crates of origin/main) and
# the C++ `loa_interop_tests`, then runs every interop check.
#
#   LOA_RUST_SRC   checkout holding the Rust `crates/` (default ../omp-gui-cpp
#                  next to this repository's worktree)
#   BUILD_DIR      C++ build directory (default build at the repo root)
#   Extra arguments go to loa_interop_tests (doctest flags, e.g. -tc='journals*').
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../.." && pwd)"
rust_src="${LOA_RUST_SRC:-/home/tai/Projects/harnessApp/omp-gui-cpp}"
build="${BUILD_DIR:-$repo/build}"
export PATH="$HOME/.cargo/bin:$PATH"
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$HOME/.cache/loa/rust-interop-target}"
export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-3}" CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-3}"

if [[ ! -d "$rust_src/crates/loa-p2p" ]]; then
  echo "run.sh: no Rust crates at $rust_src/crates (set LOA_RUST_SRC)" >&2
  exit 2
fi
# Cargo.toml path-depends on ../rust-src/crates; the link is not committed.
ln -sfn "$rust_src" "$here/rust-src"

cargo build --release --manifest-path "$here/rust/Cargo.toml"
rust_bin="$CARGO_TARGET_DIR/release/loa-interop"

# The self-hosted relay the relay checks run: iroh-relay 1.5 (feature `server`), built once.
relay_root="${LOA_IROH_RELAY_ROOT:-$HOME/.cache/loa/iroh-relay}"
relay_bin="$relay_root/bin/iroh-relay"
if [[ ! -x "$relay_bin" ]] || ! "$relay_bin" --version | grep -q " 1\.5\."; then
  cargo install iroh-relay@1.5.0 --features server --locked --root "$relay_root" --target-dir "$relay_root/target"
fi

cmake -S "$repo/cpp" -B "$build" -G Ninja -DLOA_INTEROP=ON -DLOA_INTEROP_RUST="$rust_bin" -DLOA_IROH_RELAY="$relay_bin"
cmake --build "$build" --target loa_interop_tests
LOA_INTEROP_RUST="$rust_bin" LOA_IROH_RELAY="$relay_bin" "$build/tests/interop/loa_interop_tests" "$@"
