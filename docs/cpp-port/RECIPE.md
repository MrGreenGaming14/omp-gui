# C++ rewrite recipe

Porting spec for the C++ rewrite on branch `cpp-refactor`. Issues are labeled `cpp-port` and titled `CPP_PORT: …`; execution steps are in [RUNBOOK.md](RUNBOOK.md).

## Rewrite rules

- **Source of truth.** The Rust app is the spec. Since the cutover (#410) `cpp-refactor` has no `crates/` directory; read the Rust code on `origin/main` (for example in a separate read-only worktree). Port its behavior and public surface, not its internals.
- **Libraries.** Each one lives in `cpp/libs/<name>/` (the library names are in the [crate → library map](#crate--library-map) below) and contains:
  - `CMakeLists.txt` declaring the `STATIC` library `loa_<name>` and the test executable `loa_<name>_tests`;
  - `include/loa/<name>/*.hpp`;
  - `src/*.cpp`;
  - `tests/*.cpp`.
- **Language.**
  - C++23, with `std::expected<T, loa::runtime::Error>` (or the library's own error type) for fallible APIs. Exceptions never cross a library's public API.
  - Namespace `loa::<name>`.
  - Async code uses Asio C++20 coroutines on the `loa::runtime` executor.
  - Rust traits become abstract classes. Rust `Arc<dyn T>` becomes `std::shared_ptr<T>`.
- **Architecture** (as in `docs/ARCHITECTURE.md`, "Dependency rules"):
  - Contracts (`loa::contracts`) depend only on `loa::runtime` and `loa::core`.
  - A library that needs another library's functionality declares a port (abstract class), and `loa-qt` (`cpp/app`) wires in the implementation.
  - UI modules never spawn a harness, open a socket or read the journal.
- **Formats stay byte-identical with the Rust app:** journal and patch protobuf, snapshots, SQLite schemas, files on disk, config TOML and YAML, key files, keychain entries, `omp/control/1`, `omp/session/1`, `omp/folder/1`, `omp/surface/1`, port 31415, ALPNs, mDNS records and grant tokens. Each format has a golden fixture in `cpp/tests/golden/` (from F5) that the C++ code must decode and re-encode identically.
- **Compile speed.**
  - Heavy headers (Asio, toml++, cpp-httplib, Qt) go only in `.cpp` files or behind `target_precompile_headers`. Public headers forward-declare.
  - One translation unit (TU) per header-only third-party library implementation.
- **Platforms.** Port every Rust `cfg(target_os …)` branch 1:1 behind `#if` blocks. Only Linux is built and verified.

## C++ dependency map

| Rust | C++ |
| --- | --- |
| tokio, futures, async-trait | standalone Asio (`libasio-dev`) with C++20 coroutines; `loa::runtime` owns the `io_context` threads |
| serde_json | yyjson 0.10.0 (CMake `FetchContent`, pinned tag) wrapped in `loa::json` |
| prost | hand-written wire codec `loa::proto` in `cpp/libs/runtime` (varint, zigzag, fixed32/64, length-delimited) plus a hand-written encode/decode per message, matching prost field numbers |
| rusqlite | sqlite3 |
| toml, serde_ignored, serde_path_to_error | toml++ (`TOML_HEADER_ONLY=0`, one TU), with unknown-key reporting by dotted path in `loa::settings::app` |
| toml_edit (loa-models) | targeted line-based edits that keep untouched lines byte-identical |
| yaml-rust2 | yaml-cpp |
| reqwest, rustls, webpki-roots | libcurl (system CA store) |
| axum, hyper | cpp-httplib (one TU) |
| rmcp | in-house MCP in `cpp/libs/mcp`: JSON-RPC 2.0 over stdio and streamable HTTP; client in T1, server in T2 |
| russh, russh-sftp | libssh, `ssh-agent` auth only |
| iroh (QUIC transport, relay client) | native QUIC in `cpp/libs/p2p/src/quic/`: ngtcp2 1.26 (CMake `FetchContent`, pinned tag, static, GnuTLS backend) + system GnuTLS (`libgnutls28-dev`, RFC 7250 raw ed25519 keys), wire-compatible with iroh 1.5 direct paths; in-house iroh-relay 1.5 client (WebSocket upgrade, challenge auth, datagram frames) |
| biscuit-auth | `biscuit-capi` fork on 6.0, prebuilt static library (F4) |
| ed25519-dalek, sha1/sha2, hmac, getrandom, zeroize, rcgen, tokio-rustls | OpenSSL 3 (EVP, `RAND_bytes`, `OPENSSL_cleanse`, X509 self-signed ed25519 certs, TLS 1.3) |
| yamux | in-house yamux in `cpp/libs/p2p`, wire-compatible with Rust `yamux` 0.14 |
| mdns-sd | mjansson/mdns 1.4.3 (`FetchContent`), same service type and TXT records |
| keyring | libsecret on Linux; Keychain and Credential Manager behind `#if` |
| alacritty_terminal, portable-pty | libvterm plus `forkpty` (ConPTY behind `#if _WIN32`) |
| chromiumoxide | in-house CDP client over a minimal RFC 6455 WebSocket client on Asio (local `ws://`) |
| x11rb | libxcb (+shm, xtest) |
| hayro | QtPdf `QPdfDocument` |
| calamine, rust_xlsxwriter, docx-rs, zip, quick-xml | minizip + pugixml (xlsx/docx read), libxlsxwriter (xlsx write), libarchive (zip/tar in the updater) |
| image, png, jpeg-decoder, jpeg-encoder | libpng, libjpeg-turbo (decode and encode), libwebp, giflib; stb_image only for BMP |
| rusty_h264 | openh264 |
| ab_glyph | stb_truetype |
| flate2, crc32fast | zlib |
| similar | in-house Myers line and inline diff `loa::runtime::diff` |
| ignore | in-house gitignore matcher in `loa::runtime` (nested files, negation, `**`) |
| notify-rust | libnotify |
| semver | in-house `loa::runtime::semver` |
| tracing | `loa::log` (levels from env `LOA_LOG`, stderr) |
| tempfile | `mkstemp`/`mkdtemp` RAII wrappers in `loa::runtime` |
| iced, iced_test | Qt 6.4 Widgets, QtSvg, QtPdf; logic tests on C++ `State` with doctest |
| iced markdown | md4c |

F1 apt line (also used by CI):
```
sudo apt-get install -y build-essential cmake ninja-build ccache qt6-base-dev qt6-pdf-dev qt6-svg-dev qt6-tools-dev qt6-image-formats-plugins libsqlite3-dev libssl-dev libgnutls28-dev libcurl4-openssl-dev libssh-dev libvterm-dev libarchive-dev libsecret-1-dev libjpeg-turbo8-dev libpng-dev libwebp-dev libgif-dev zlib1g-dev libopenh264-dev libtomlplusplus-dev doctest-dev libasio-dev libpugixml-dev libxlsxwriter-dev libcpp-httplib-dev libstb-dev libnotify-dev libxcb1-dev libxcb-shm0-dev libxcb-xtest0-dev libmd4c-dev libyaml-cpp-dev libminizip-dev
```
F4 also needs a Rust toolchain (`rustup`, stable) to prebuild the biscuit FFI static library once. Its Cargo target directory is `${LOA_RUST_FFI_TARGET:-$HOME/.cache/loa/rust-ffi-target}`, shared across worktrees. The QUIC transport needs no Rust: ngtcp2 is fetched and built by CMake (a few seconds) and GnuTLS comes from `pkg-config gnutls`.

## Qt UI rules

- `cpp/ui/<name>/` contains:
  - `state.hpp/.cpp`: plain C++, no Qt. It defines `struct State`, `using Message = std::variant<…>`, `using Event = std::variant<…>`, and `std::pair<loa::runtime::Task, std::optional<Event>> State::update(Message)`. `loa::runtime::Task` mirrors `iced::Task`.
  - `view.hpp/.cpp`: a `QWidget` subclass. It renders `const State&`, emits Messages through one `message(Message)` signal and never mutates `State`.
- Session data arrives as `const loa::core::Dom&` or as patches.
- Colors come only from `loa::ui::theme` tokens, which map the iced extended palette names 1:1. No color literals.
- Custom widgets call `setAccessibleName`.

## Header hygiene

Measure with `cpp/scripts/include_trace.py build <tu>` (preprocessed lines and which of our headers first pulled in Asio, Qt or toml++), `cpp/scripts/include_graph.py` (fan-in of every project header) and `cpp/scripts/ninja_stats.py build/.ninja_log` (time per area and per TU).

- **Cost of one include, in preprocessed lines:** `<asio.hpp>` 210k, `<asio/awaitable.hpp>` 113k, `<asio/any_io_executor.hpp>` 100k, any Qt widget header 160k, `<QObject>` 144k, `<toml++/impl/forward_declarations.hpp>` 68k, `<format>` 57k. A header that names one of these reaches every TU that includes it, transitively.
- **State headers stay Qt-free**, as the Qt UI rules require. For kit types, include the narrow header: `loa/ui/kit/widgets/screen.hpp` (`Msg`, `Screen`), `widgets/heights.hpp` (`Heights`, `Range`, `scroll_target`) or `widgets/form.hpp`. Never include `loa/ui/kit/widgets.hpp` or `virtual_list.hpp` from a state header.
- **Contract and library headers stay Asio-free.** Use `contracts::Awaitable<T>` from `loa/contracts/async.hpp`, which forward-declares the type. A by-value awaitable in a template body needs a return type that depends on the template parameter. Define the body out of class and pair it with `extern template` and an explicit instantiation in the TU that runs the coroutine; `contracts::Tool<A>` is the pattern.
- **Channels and other Asio state** live in their own header (`login_channels.hpp`, `rpc_channel.hpp`, `surface_channel.hpp`). Other headers forward-declare the struct and hold it through `std::shared_ptr`. Only the `.cpp` files that send or receive include the channel header.
- **No umbrella `<asio.hpp>`** in new code. Include the pieces you use (`asio/steady_timer.hpp`, `asio/this_coro.hpp`, `asio/use_awaitable.hpp`, `asio/post.hpp`, `asio/co_spawn.hpp` and so on). `loa/app/perform.hpp` brings in only `asio/awaitable.hpp`.
- **Third-party types in public headers** are forward-declared from one place. For toml++, that place is `loa/runtime/toml_fwd.hpp`.
- **Polymorphic classes built on templates** (`TypedArea<Derived>`, `Tool<A>`) declare their destructor in the header and define it out of line (`State::~State() = default;` in the `.cpp`). Otherwise every TU that destroys a `unique_ptr<State>` instantiates the whole vtable, including the `std::visit` dispatch. `app/src/areas.cpp` used to instantiate all 12 areas this way.
- **Inline code** in a header must stay small and non-template-heavy. Move `std::visit` dispatch and large lambdas into the `.cpp`.
- **Large message variants are `loa::runtime::Thin<...>`** (`loa/runtime/thin.hpp`), not `std::variant`. Copy, move, destroy and `==` are declared in the header and compiled once, in the family's own `.cpp`: include `loa/runtime/thin_impl.hpp` and write `LOA_THIN_INSTANTIATE(Family);` (plus `LOA_THIN_INSTANTIATE_EQ` / `_DEFAULT` when used). Storage stays inline, with no allocation. Construct as before (`Message{msg::X{...}}`). Dispatch through the unqualified, ADL-found `visit(f, m)`, `get_if<T>(&m)`, `get<T>(m)` and `holds_alternative<T>(m)`, never `std::`. These also work on plain `std::variant`. A nested `std::variant` makes every TU that moves the outer message instantiate the whole tree; for `models.cpp`, `app::Message` alone was 9k of its 30k weak symbols.

### Precompiled header candidates

These are stable and heavy, so they are the candidates for `target_precompile_headers`:
- **Third-party:** `<asio/awaitable.hpp>`, `<asio/steady_timer.hpp>`, `<asio/use_awaitable.hpp>` and `<asio/experimental/channel.hpp>`, used by most harness, surfaces, p2p and app TUs; `<QWidget>`, `<QObject>` and the layout headers for `ui/*` views and `app`; `<format>`, `<variant>`, `<expected>`, `<chrono>`, `<filesystem>`.
- **Our own headers:** `loa/runtime/error.hpp`, `loa/core/value.hpp`, `loa/core/schema.hpp`, `loa/core/dom.hpp`, `loa/contracts/harness.hpp`, `loa/runtime/json.hpp`.

## Test policy

- **Port** each crate's integration tests (`tests/`) and public-API unit tests to doctest in `tests/`. **Do not port** tests that only check private implementation details, or `iced_test` render and pixel tests.
- **Fast iteration:** build and run only your own target. No full-tree builds while iterating.
- **Standard acceptance for library issues:**
  - [ ] `cmake --build build --target loa_<name>_tests && ./build/libs/<name>/loa_<name>_tests` passes.
  - [ ] Golden fixtures for this library's formats round-trip byte-identically.
- **Standard acceptance for UI issues:**
  - [ ] `cmake --build build --target loa_ui_<name>_tests loa-qt` succeeds.
  - [ ] The state tests pass.
  - [ ] `QT_QPA_PLATFORM=offscreen timeout 5 ./build/app/loa-qt --smoke <screen>` exits 0.
- **P3 additionally:**
  - [ ] A C++ node and a Rust node built from `origin/main` connect over QUIC on loopback and exchange one `omp/control/1` message.
  - [ ] The same works over the TCP fallback.

### Running the Rust-node interop tests

Three `loa_p2p_tests` cases talk to a Rust node: `interop: ... both ways` (iroh QUIC), `interop: ... over the TCP fallback`,
and the `yamux-decode` half of `golden: the C++ client's bytes are byte-identical to cpp-client.bin`. They need the Rust
helper `cpp/libs/p2p/tests/interop` from `ecc0cf0`, the last commit with the Rust workspace. Without
`LOA_P2P_RUST_NODE` they pass without running and print `SKIPPED: ... set LOA_P2P_RUST_NODE`. To run them:

```sh
git worktree add ../omp-gui-rust ecc0cf0
cd ../omp-gui-rust/cpp/libs/p2p/tests/interop
cp ../../../../../Cargo.lock . && CARGO_TARGET_DIR=~/.cache/loa/p2p-interop-target cargo build
export LOA_P2P_RUST_NODE=~/.cache/loa/p2p-interop-target/debug/loa-interop
cd - && ./build/libs/p2p/loa_p2p_tests -tc='interop*,golden: the C++ client*'
```

The helper serves an echoing `omp/control/1` on seed `[1; 32]` (`serve`, `tcp-serve`, printing `ADDR <addr>`), dials one
on seed `[2; 32]` (`dial`, `tcp-dial <key> <addr>`, printing `RUST DIAL OK`), and decodes yamux captures (`yamux-decode`).

The C++/Rust suite in `cpp/tests/interop` (`run.sh`) covers the same ground against the Rust crates directly, plus the
QUIC transport both ways and the relay: `run.sh` also builds `iroh-relay` 1.5 (`cargo install iroh-relay@1.5.0 --features
server` into `~/.cache/loa/iroh-relay`) and runs it locally for the `relay:` cases.

Grant tokens cross the other way through `cpp/tests/format_golden_gen`: `LOA_TRUST_WRITE_TOKEN=/tmp/t.bin
./build/libs/trust/loa_trust_tests -tc='a token minted here*'`, then `cargo run -- verify-token /tmp/t.bin` there prints
`RUST VERIFY OK <grant id>`.

### Running the tests under ThreadSanitizer

```sh
unset LD_PRELOAD   # a preloaded library (e.g. a shell or GPU hook) breaks the sanitizer runtime
cmake -S cpp -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=thread -O1 -g" -DCMAKE_CXX_FLAGS="-fsanitize=thread -O1 -g" \
  -DCMAKE_JOB_POOLS=link=1 -DCMAKE_JOB_POOL_LINK=link
CMAKE_BUILD_PARALLEL_LEVEL=2 cmake --build build-tsan --target loa_<name>_tests
TSAN_OPTIONS="suppressions=$PWD/cpp/tests/tsan.supp halt_on_error=0" \
  setarch "$(uname -m)" -R ./build-tsan/libs/<name>/loa_<name>_tests
```

- `setarch -R` disables ASLR: TSan's shadow mapping fails ("unexpected memory mapping") under the kernel's high-entropy
  mmap randomization.
- `cpp/tests/tsan.supp` suppresses only stacks containing a Rust frame (v0 symbols `_R…`, Rust std/registry sources,
  biscuit's `loa_bsc_*`): the biscuit FFI library is built by cargo without TSan instrumentation, so its
  tokio synchronisation is invisible and every handoff reads as a race. The one C++ entry is Asio's
  `shared_target_executor` release, ordered by an acquire fence TSan does not model (GCC's `-Wtsan` warning). Any other
  report is real.
- Never hold a `std::mutex` lock across `co_await` (the coroutine may resume on another executor thread), and complete
  blocking work through `loa::runtime::offload` / `loa::runtime::Completion` (`loa/runtime/asio/offload.hpp`) rather than
  posting from a detached thread: a raw post races the context's destructor.

## Crate → library map

The Rust workspace on `origin/main` has 27 crates. Each maps to one C++ target; the general rule (`cpp/libs/<crate without loa->`) holds except where noted.

|Rust crate|C++ target|Namespace|
|---|---|---|
|`loa-util`|`cpp/libs/runtime` (folded into the foundation library)|`loa::runtime`|
|`loa-core`|`cpp/libs/core`|`loa::core`|
|`loa-contracts`|`cpp/libs/contracts`|`loa::contracts`|
|`loa-view`|`cpp/libs/view`|`loa::view`|
|`loa-bus`|`cpp/libs/bus`|`loa::bus`|
|`loa-session`|`cpp/libs/session`|`loa::session`|
|`loa-settings`|`cpp/libs/settings`|`loa::settings`|
|`loa-runtime`|`cpp/libs/app_runtime` (renamed: `runtime` is the foundation library)|`loa::app_runtime`|
|`loa-harness`|`cpp/libs/harness` (one subdirectory per adapter)|`loa::harness`|
|`loa-mcp`|`cpp/libs/mcp`|`loa::mcp`|
|`loa-remote`|`cpp/libs/remote`|`loa::remote`|
|`loa-projects`|`cpp/libs/projects`|`loa::projects`|
|`loa-models`|`cpp/libs/models`|`loa::models`|
|`loa-surfaces`|`cpp/libs/surfaces` (one subdirectory per module: proto, vnc, browser, docs, hub)|`loa::surfaces`|
|`loa-trust`|`cpp/libs/trust`|`loa::trust`|
|`loa-p2p`|`cpp/libs/p2p` (in-house yamux lives here)|`loa::p2p`|
|`loa-sandbox`, `loa-sandbox-stub`|`cpp/libs/sandbox`, executable `loa-sandbox-stub`|`loa::sandbox`|
|`loa-updater`|`cpp/libs/updater`|`loa::updater`|
|`loa-ui-kit`|`cpp/ui/kit` (theme tokens are `loa::ui::theme`)|`loa::ui::kit`|
|`loa-ui-shell`, `loa-ui-session`, `loa-ui-panel`, `loa-ui-terminal`, `loa-ui-surface`, `loa-ui-settings`|`cpp/ui/<name>`; a crate with several screens gets one `state`/`view` pair per screen|`loa::ui::<name>`|
|`loa-app`|`cpp/app` (executable `loa-qt`)|`loa::app`|

UI modules depend only on `loa::view` and `cpp/ui/kit` (plus `cpp/ui/shell` and, for `session`, `cpp/ui/panel`), never on contracts, settings, surfaces or any domain library; contract types reach them as `loa::view` re-exports. See "Dependency rules" in `docs/ARCHITECTURE.md`. Where the Qt UI rules say session data arrives as `loa::core::Dom`, read: as the `loa::view` session view models.

The session bus (`loa::bus`, #351) validates and persists patches before updating the DOM and publishing. Use `subscribe_seq` to start from a journal replay without copying the live DOM, `Policy::every_patch` for replication, and `Policy::coalescing` only for UI mirrors. A `Lagged` event identifies the first missing sequence; replay or resubscribe before consuming more patches. `loa::bus::frame` owns the shared little-endian record framing and CRC32.
