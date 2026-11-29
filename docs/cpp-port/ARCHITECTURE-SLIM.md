# ARCHITECTURE-SLIM: the shape of `cpp/` (branch `cpp-port/slim2`)

This describes the tree as built. Where a module still differs from the target, §8 says so.

## 1. Constraints

- **Size.** The goal is `wc -l` over `*.cpp *.hpp *.h *.inc *.proto` in `cpp/` ≤ 75,000, tests included, excluding vendored code (`third_party`, `vendor`, the Rust `biscuit_ffi/fork`). The figures are in §9.
- **No feature loss.** Every subsystem and user-visible feature survives (§6). "Smaller" means fewer layers.
- **Platform branches.** Every Windows, macOS and Linux `#if` branch is kept. Branches were moved with their code, not deleted.
- **No Rust parity.** Byte compatibility with the Rust implementation, parity comments and Rust-shaped APIs are not requirements.

## 2. Principles

1. **One pattern per concern** (§3). A second way of doing the same thing is a defect.
2. **Concrete classes by default.** An interface (virtual base or `std::function` struct) exists only when there are at least two production implementations, or when it crosses a process boundary. Tests use the real class against temp dirs, loopback sockets, in-memory SQLite or a scripted child process. There are no mocks.
3. **Data tables over hierarchies.** Harnesses, commands, settings fields, p2p protocols, sandbox providers, updater gates and theme roles are each rows in one table.
4. **One or two public headers per lib**, split by feature rather than by layer. Private headers live in `src/`.
5. **The GUI calls libs directly.** There is no view-model lib, no message ladder, and no port between two features of the same binary.
6. **Delete on the way.** When an API moves, every caller migrates in the same change.

## 3. One pattern per concern

| Concern | The pattern |
|---|---|
| Errors | `loa::Result<T>` = `std::expected<T, loa::Error>`, with `Error{Errc code; std::string msg}` (`runtime/error.hpp`), created by `loa::fail(Errc::x, msg)`. Context is added as a prefix: `fail(e.code, "opening " + p + ": " + e.msg)`. There are no per-module error types; the legacy `ErrorCode`/cause chain/`message()` are gone. |
| Async (libs) | Calls block. Long-lived objects own a `std::jthread` and deliver to a `std::function` sink on that thread; cancellation uses `std::stop_token`. Network reactors stay inside their lib: asio + ngtcp2 in p2p, asio + libwebsockets in surfaces. |
| Async (GUI) | `ui::async(owner, job, then)` (`ui/core/async.hpp`) runs `job` on `QThreadPool::globalInstance()` and posts `then` back through a `QPointer` guard. Periodic work uses `QTimer`. Lib sinks are marshalled the same way. `ui::spawn` (asio awaitable) remains only for the legacy executor users (§8). |
| Files | `runtime::fs::write_atomic` (temp + rename), with one text format per file. |
| Sessions on disk | `bus::Journal`: one class per session file. It covers create/open/lock, append, fsync policy, torn-tail recovery, truncate (rewind), snapshots, meta/fork links, list and remove. |
| SQLite | `runtime::Db` (`runtime/db.hpp`, target `loa_runtime_sqlite`): `open` (WAL + pragmas), `migrate(steps)` on `user_version`, `exec`/`query` with row lambdas, `transaction`. Users: trust grants, p2p peers, remote audit. |
| Processes | `runtime::Process` / `runtime::run` (`runtime/proc.hpp`): argv/env/cwd, pipes, kill-tree, wait with timeout. Two branches: POSIX `posix_spawn` with a process group, and Windows `CreateProcessW` in a kill-on-close job object. Every child goes through it: harness transports, MCP stdio, the sandbox process provider, the Chrome launch, updater, Tailscale and CLI probes. `which`/`resolve` are in `fs.hpp`; `shell_quote`/`parse_version` are in `util.hpp`. |
| JSON | `runtime/json.hpp` (yyjson). |
| TOML / YAML | toml++ and yaml-cpp. Structs declare `LOA_FIELDS(T)` field tables that drive load/save and defaults. Unknown TOML keys are kept as native TOML. omp's YAML files are edited in place (`settings/src/yaml.cpp`) so that comments survive. |
| Binary wire | protobuf-lite from `.proto` via `loa_proto()`: `bus/proto/bus.proto`, `p2p/proto/p2p.proto`, `surfaces/proto/surface.proto`. Hand framing is used only for RFB, yamux, QUIC and the sandbox stub. |
| Registries | One static table per kind, as a `std::span<const Row>` plus `find(id)`: `harness::catalog()`, `ui::CommandTable`, the sandbox provider table, the p2p protocol table and the updater gate table. |
| Harnesses | `harness::catalog()` lists `Harness{meta, dialect(), account(exe), native}` rows. `harness::Engine` is the only session implementation: it owns the `runtime::Process`, one `Transport` (JSON lines, JSON-RPC 2.0 or HTTP/SSE, chosen by `Framing`) and the turn state, and writes patches to a `core::PatchSink`. A `Dialect` is a set of per-session lambdas (`launch`, `open`, `send`, `decode`, `closed`, `state`, `models`, `subagent`, `stop`) plus `Caps`. A command missing from `Caps` returns `unsupported` from the Engine. |
| Tools | `contracts::ToolSpec{name, description, input_schema, read_only, destructive, run}` with a blocking `run(CallCtx, Json) -> Result<ToolOutput>`. Every tool provider returns `std::vector<ToolSpec>`: `mcp::host_tools`, `remote::tools`, `projects::Service::tools`, `surfaces::tools`, `sandbox::Service::host_tool`. Sessions receive them in `SessionConfig::host_tools`. |
| Ports / DI | Constructor arguments taking concrete objects. `std::function` is used only where behaviour varies per row (Dialect, Command::run, gates) or crosses into the GUI (`projects::Summarize`, `bus::Authorize`). |
| UI composition | One `QWidget`/`QObject` class per feature, which owns its state; public methods are actions and Qt signals are outputs. `Services` holds the lib objects, `Workbench` holds non-owning pointers to the features, and `SessionRuntime` runs Engines. Features are retained and updated in place. |
| Commands / keys | `ui::Command{id, title, section, keys, slash, help, when, run, each}` rows in one `CommandTable`. The palette, the `/` popup and the shortcuts all read it. |
| Theme | `ui::Theme` (named roles from built-in TOML in `ui/kit/themes`) plus one `apply()` that builds the palette and stylesheet. |
| Logging | `runtime/log.hpp`; the filter comes from `LOA_LOG`. |
| Tests | One doctest binary per module (`loa_add_test`) of table-driven boundary cases (§7). The GUI's `screens_test` opens every screen and command offscreen and replaces `loa-qt --smoke`. |

## 4. Dependency order

```text
runtime → core → contracts → bus → session → harness → models
runtime → settings → (projects, updater) ; trust → p2p (+ bus) ; mcp (settings, toml++)
sandbox (harness, privately) ; remote ; surfaces (contracts, asio, lws)
ui (loa_ui) → every lib ; app (loa-qt: main.cpp) → ui
```

There are no cycles. `mcp` does not link harness; its omp bridge is its own JSON-lines client on `runtime::Process`. `p2p` defines `DEFAULT_PORT` itself and does not link settings.

## 5. Modules

Public headers are under `include/loa/<lib>/`; private ones are in `src/`. Each lib has `tests/` with its own fixture header where needed.

### runtime
- **Headers:** `error`, `db`, `proc`, `fs` (fs, gitignore walker, tempfile, `which`/`resolve`, `write_atomic`, `os_error`), `json`, `log`, `diff` (linear-space Myers, unified/split hunks), `util` (semver, RFC 3339 time, text/utf8, `shell_quote`, `parse_version`, `kvm_available`).
- **Sources:** `error db diff fs json log proc util` + `executor`.
- **Legacy, kept for callers:** `executor.hpp`, `asio/offload.hpp`, and the one-line forwards `exec.hpp` (`exec::which`), `time.hpp`, `tempfile.hpp` and `text.hpp` (§8).

### core
`value`, `dom` (DOM, patch, sink, `DomWriter`, `Draft`), `rewind`, `xml` (export), `schema` (the only schema), `base64`. The testkit is in `tests/support/include/loa/core/testkit.hpp`.

### contracts
Value types only, with no virtuals:
- `harness.hpp`: `HarnessMeta`, `Traits`, `Caps`, `SessionConfig`, `Mode`, `Launch`, `Command` and `Event` variants, `SessionState`, `NativeOps`.
- `session.hpp`: session and subagent values.
- `surface.hpp`: surface descriptors and frames shared by surfaces, mcp and ui.
- `tools.hpp`: `ToolSpec`, `ToolOutput`, `CallCtx`.
- `account.hpp`: `AccountOps`, `HarnessAccount`, `LoginUpdate`, `StoredCredential`.

### bus
- `bus.hpp`: `Bus` (live subscribers with lag counts and coalescing), `SessionWriter`, subscriptions, `Authorize`, `NodeKey`, and the protobuf codec.
- `journal.hpp`: `Journal`.
- `proto/bus.proto`

### session
`session.hpp`: `Library` on `bus::Journal` (list, load, create, open, fork, rewind, compact, remove, close, native import/export), plus `PlanGate` (`src/plan.cpp`) and turn hooks (rules files, Advisor review via `harness::summarize`).

### harness
- **Public:** `harness.hpp` declares `catalog()`, `find()`, `accounts()`, `open_url()`, native discovery, the omp project history/validation helpers, `summarize()`, `Engine`, `Dialect` and `Framing`.
- **`src/engine/`**:
  - `engine.cpp`: turn state machine, decisions and DOM writes.
  - `transport.{hpp,cpp}`: JSON lines, JSON-RPC and HTTP/SSE over `Process`.
  - `account.{hpp,cpp}`: CLI login, probe, config docs and the URL opener, with the Win/mac/Linux branches.
  - `catalog.cpp`: the catalog rows.
  - `native.cpp`: shared native walker.
- **Per-harness directories:** `omp/`, `omp2/`, `claude/`, `codex/`, `opencode/`, `acp/`. Each has `<h>.cpp` (the Dialect), `mapper.{hpp,cpp}` (native frames → DOM) and, where supported, `native.cpp` (import/export). `acp/host.cpp` serves ACP host requests. `opencode/ids.hpp` is opencode-specific.
- **Shared helpers:** `src/kit.hpp` (`kit::jx` JSON pointers, `LOA_BIND`/`LOA_CHECK`).
- **Tests:** `harness_test` (catalog, engine against a scripted `sh` child, native round trips) and `replay_test` (recorded streams in `tests/fixtures` → golden DOM, per harness).

### models
`service.hpp`: a blocking `models::Service` covering providers, catalog, role assignment, workflows, credentials, sign-in/out (login runs on its own thread and reports `LoginUpdate`s) and `open_url`. `default_parts()` fills it from `harness::accounts()`.

### settings
- **Headers:** `settings.hpp` declares the app `Config` (`config.toml`) and `Store` (atomic save, `edit`, `watch(callback)`, live reload). `models.hpp` declares `settings::omp` (models.yml, config.yml, selector, keys, login config, agents, workflows).
- **Sources:**
  - `settings.cpp`
  - `models.cpp`
  - `yaml.cpp`: comment-preserving YAML editor.
  - `workflows.cpp`: `RULES.md` sections.
  - `screen.cpp`: Models screen read/diff-apply.

### projects
`projects.hpp`: `Service` covers projects, `.omgui` folder links, session include/exclude, a debounced digest rebuild on a `jthread` (`digest.cpp`), BM25 search with paging and read/search tools (`search.cpp`), context injection, and the `Summarize` function type.

### updater
`updater.hpp`: `Updater` handles GitHub/npm feeds, check, download (sha256/sha512), strict Ed25519 verify, safe unpack, stage, swap between turns, rollback and pins/holds. It is split into `updater.cpp`, `stage.cpp` (with the Win/mac/Linux apply branches), `net.cpp` and `gates.cpp`. The gates (tool schemas, session format, config schema, RPC range, contract failures, LLM changelog review) are one table.

### trust
- `key.hpp`, `key.cpp`: device keypair, `NodeIdentity` and `KeySource`. Keychains are `#if` branches in one place: macOS Security, Windows DPAPI/CredMan, Linux libsecret, and a file fallback with a Windows owner-only ACL. ed25519 is done on OpenSSL.
- `token.hpp`, `token.cpp`: biscuit issue/verify/attenuate/renew/extend/reshare/revoke and scopes, over the C header `biscuit_ffi/include/loa/biscuit_ffi/loa_biscuit.h`. `biscuit_ffi` only builds the Rust crate.
- `store.hpp`, `store.cpp`: `Store::open(path, NodeIdentity)` holds grants and revocations on `Db`, plus `verify`.
- `src/chain.hpp`

### p2p
- **Public:** `node.hpp` declares `Node` (`open_with_grants`, pair, peers, remote sessions, folders, `authorizer()`) and `BusSessions`.
- **Sources:**
  - `node.cpp`: facade and ALPN/protocol dispatch.
  - `quic.{hpp,cpp}`: ngtcp2 QUIC.
  - `relay.cpp`: iroh relay client.
  - `transport.cpp`: dialing, plus the TCP+TLS fallback after 400 ms.
  - `mux.cpp`: yamux.
  - `wire.{hpp,cpp}` and `proto/p2p.proto`
  - `discovery.cpp`: mDNS and Tailscale.
  - `protocols.cpp`: control, folder and app-added protocols, as table rows.
  - `session.cpp`: session mirror and projection.
  - `peers.cpp`: on `Db`.

### sandbox
- **Public:** `sandbox.hpp` declares `Service`, `Config`, `Kind`, `probe()`, `runs()`, `WorkerJournal`, `PeerLink`, `Channel` and `host_tool`.
- **Sources:**
  - `sandbox.cpp`: service, runs, and the worker on `harness::Engine`.
  - `provider.cpp`: the provider table. Rows are process (`Process`), OS isolation (Linux namespaces, macOS sandbox-exec, Windows job), VM (`LOA_SANDBOX_VM`), docker, firecracker, ssh and peer.
  - `sync.cpp`: shared/copied workspace and ovnfs (`LOA_SANDBOX_OVNFS`).
  - `proto.{hpp,cpp}`: the stub wire format.
  - `ssh_config.{hpp,cpp}`: ssh aliases.
  - `stub/main.cpp` (`loa-sandbox-stub`, POSIX and Windows halves). The host and the stub must be upgraded together.

### remote
- **Public:** `remote.hpp` declares `Service`, `ServiceConfig`, `Audit::open`, the host list, `PromptQueue`, `Shell`, `resolve_host`, `tools()` and `RemoteHttp`.
- **Sources:**
  - `hosts.cpp`: ssh config, ProxyJump, known_hosts, certificates and the agent.
  - `ssh.cpp`: libssh exec, pty, SFTP and port forwards.
  - `service.cpp`: `remote_bash`/`remote_file` tools, limits, cancel, and the MCP server.
  - `audit.cpp`: on `Db`.

### mcp
- **Headers:** `mcp.hpp` declares `Spec`, import, `Manager` and `host_tools`. `server.hpp` declares `ToolSetMcp` with blocking `serve`/`serve_http`.
- **Sources:**
  - `spec.cpp`: spec, import from Claude/Cursor/Codex (toml++), tool filter.
  - `client.cpp`: stdio over `Process`, streamable HTTP with session/resume, handshake and backoff supervisor.
  - `server.cpp`
  - `bridge.cpp`: `OmpExecutor`, which exposes omp tools to other harnesses.
- **Persistence:** the `Manager` saves to the settings store when it has one.
- **Tests:** `tests/fake_server.cpp` builds `loa_mcp_fake_server`.

### surfaces
- **Headers:** `pixels.hpp` (pixels, `CaptureMode`, `FrameFeed`, `InputLog`), `proto.hpp`, `video.hpp`, `vnc.hpp`, `browser.hpp`, `docs.hpp`, `hub.hpp`.
- **Sources:**
  - `hub.cpp`, `hub_tools.cpp`: `SurfaceHub` with `open(OpenRequest)`, declared MCP surfaces, DOM tools and the video endpoint.
  - `browser.cpp`: CDP over libwebsockets, Chrome via `Process`, and Linux x11/Xvfb capture.
  - `vnc.cpp`: RFB with its decoders and input.
  - `video.cpp`: openh264 and the ffmpeg hardware encoders (`LOA_SURFACES_REMOTE_VIDEO`).
  - `docs.cpp`, `docs_docx.cpp`, `docs_xlsx.cpp`, `docs_pptx.cpp`, private `ooxml.hpp`: OOXML, PDF (QtPdf) and images.
  - `proto.cpp`: `surface.proto`, mailbox, fragments, transport and viewer. It uses asio coroutines internally.
  - `pixels.cpp`
- **Blocking calls:** surface methods and the hub calls block. They must not be made from the hub executor's own threads.

### GUI: `ui/` (library `loa_ui`) and `app/` (`loa-qt`)
`app/src/main.cpp` is the whole app target. Both targets, and the ui tests, are defined in `cpp/app/CMakeLists.txt`.

| Dir | Files | Contents |
|---|---|---|
| `ui/kit` | `theme`, `widgets`, `text`, `icons` (+ `themes/`, `icons/` Lucide) | Theme roles and `apply`, form, popover, virtual list, toggler, fuzzy match, utf8 |
| `ui/core` | `workbench.hpp`, `async.hpp`, `commands`, `main_window`, `windows`, `application`, `notifier.cpp`, `usage` | `Services`/`Workbench`, `async`, the command table and palette, the frame/sidebar/right panel/overlays, detached transcript windows, boot/workspace save and restore/shutdown/theme watch, libnotify, usage window |
| `ui/session` | `runtime`, `sessions`, `composer`, `transcript`, `prose`, `decisions` | `SessionRuntime`; list/tree/branch/plan/transfer/subagents/role queue; composer; transcript rows; md4c prose; decision cards |
| `ui/panel` | `diff`, `session_tree`, `agents_pane`, `tools` | Diff (unified/split, folds), session tree, agents/jobs pane, tools page (catalog, MCP, import, hosts, remote tools) |
| `ui/settings` | `settings`, `models`, `projects`, `peers`, `peer_view`, `update_gates` (+ `update_gates_goldens.inc`) | `SettingsHost`, models/sign-in/workflows, projects, peers (pairing, folders, remote sessions), updates with gates |
| `ui/surface` | `surfaces`, `view` | Surface tab/panel/picker/runner, framebuffer decode, keys, latency |
| `ui/terminal` | `emulator` (libvterm), `terminal`, `pty.hpp`, `local/local_shell.cpp` (POSIX + Win32) | Terminal view, input, palette, SSH and local shell |
| `ui/sandbox` | `sandbox` | Sandbox page and VM toggle |
| `ui/tests` | `screens_test`, `commands_test`, `diff_test`, `markdown_test`, `terminal_test`, `text_test`, `theme_test`, `support/fixtures` | GUI boundary suites |

Composition:
- **`Services`** (`core/workbench.hpp`) is built once by `Services::load` in `application.cpp`. It holds:
  - paths, plus `settings::Store config` with `read_config` and `edit_config`;
  - `trust::NodeIdentity`/`KeySource` and `shared_ptr`s to `trust::Store grants`, `mcp::Manager`, `p2p::Node`, `bus::Bus`, `session::Library` and `models::Service`;
  - `PeerAccess`, which wraps `bus::Authorize`;
  - `projects::Summarize summarize` (empty without omp);
  - startup `warnings`.
- **`Workbench`** is passed to every feature constructor. It holds `Services&`, `SessionRuntime&` and `CommandTable&`, plus non-owning pointers to `MainWindow`, `Sessions`, `Composer`, `Transcript`, `Decisions`, `SettingsHost`, `Terminals`, `Surfaces`, `Projects`, `Peers` and `Tools`. There is no `Panel`; the right panel belongs to `MainWindow`.
- **`SessionRuntime`** (`session/runtime.hpp`) holds one `shared_ptr<harness::Engine>` per session, created through `hold(engine, writer)`. Each entry has the catalog row (`const harness::Harness*`) and its `Caps`. The `call(id, what, fn(Engine&), done)`/`command(id, what, Command)` methods run on the thread pool. `contribute` hooks add `ToolSpec`s to `SessionConfig::host_tools`. Signals carry session events, feed and completion.
- **Errors** reach the user through `report(what, Error)` and `notify`. Desktop notifications use `desktop_notify`.
- **Boot order** (`application.cpp` `build_features`):
  1. Sessions, then Peers; the p2p node opens with the app.
  2. Decisions, made by `session_page`.
  3. Settings reuse the same Peers.
- **Shutdown:** the widgets are deleted, then `SurfaceHub::shutdown()` runs, then MCP shutdown.

## 6. Where each feature lives

| Feature | Home |
|---|---|
| DOM, patches, schema, XML export, base64; rewind | `core`; `core/rewind` + `Journal::truncate` |
| Journal file: snapshots, durability, recovery, lock, fork links; live pub/sub, single writer | `bus::Journal`; `bus::Bus`, `SessionWriter` |
| Session library, plan mode, turn hooks (rules, Advisor) | `session` (+ `harness::summarize`) |
| Start/resume/fork, send, queue, interrupt, decisions, wait_idle, model/mode/effort, compact, subagents | `harness::Engine` + per-dialect `Caps` |
| omp (RPC, oneshot, validation, project history), omp2, Claude Code, Codex app-server, opencode HTTP+SSE, ACP host (opencode-acp, gemini) | `harness/src/<h>/` |
| Native list/import/export (omp, claude, codex, opencode) | `NativeOps` + `engine/native.cpp` |
| Login/logout/status, credentials, URL opener | `harness/engine/account.cpp` + `contracts::AccountOps`; `models::Service` |
| Summaries (titles, compaction, Advisor, changelogs, digests) | `harness::summarize` → `ui::Services::summarize` |
| `config.toml` (live reload, unknown keys, validation); models.yml/config.yml, keys, agents, workflows | `settings` |
| MCP client stdio/HTTP, supervisor, filter, import, server, omp bridge | `mcp` |
| Remote ssh hosts, exec/pty/sftp/forwards, tools, MCP server, audit | `remote` |
| Sandbox providers, runs, workspace sync, stub, ovnfs, VM | `sandbox` |
| Surfaces: hub, browser, VNC, video, docx/xlsx/pptx/pdf/images, protocol, pixels | `surfaces` |
| Updater: feeds, verify, stage, swap, rollback, pins, gates | `updater` |
| Projects: CRUD, `.omgui` links, include/exclude, digest, search/read tools, context | `projects` |
| Trust: grants, scopes, keychain, store | `trust` |
| P2P: discovery, QUIC/relay/TCP, yamux, control/session/folder/added protocols, peer DB, grant renewal | `p2p` |
| GUI frame, sidebar, right panel, overlays, palette, keymap, slash, detached windows, workspace restore, notifications, usage | `ui/core` |
| Transcript, composer (`/` and `@` popups, queue, history), decisions, harness/access/resume, sessions list/tree/plan/transfer | `ui/session` |
| Diff, session tree, agents pane, tools page | `ui/panel` |
| Settings: models, projects, workflows, updates + gates, peers | `ui/settings` |
| Surface view, terminal, sandbox page; themes, icons, widgets | `ui/surface`, `ui/terminal`, `ui/sandbox`; `ui/kit` |
| `loa-qt --smoke <screen>` | `ui/tests/screens_test.cpp` |

## 7. Tests

- **Layout.** There is one doctest binary per module, `loa_<lib>_tests`, holding public-boundary cases written as `Case` tables with a `SUBCASE` per row. Shared fixtures sit in each module's `tests/` (`fixture.hpp`/`support.hpp`) and in `core/tests/support` (testkit). There are no doubles in `src/`.
- **Golden data, only at external boundaries:**
  - recorded harness streams and native sessions (`harness/tests/fixtures`);
  - OOXML generated in-test;
  - a scripted RFB server, live Chrome (the case skips when Chrome is absent), and journal bytes;
  - update gate goldens.
- **Skips.** Unsupported or unavailable cases skip with a reason: the p2p relay, and the remote sshd case when no sshd is present.
- **GUI tests** (`loa_ui_tests`):
  - `screens_test` opens every screen and command offscreen over real libs.
  - The other suites cover commands, diff, markdown, terminal keys, text and theme.
  - `loa_ui_lint_literals` checks UI string literals.
- **Unit-tested internals.** `p2p` mDNS parsing and the harness replay test include private `src/` headers. Those are the only tests that do.

## 8. Remaining legacy and known deviations

- **`runtime/executor.hpp` and `runtime/asio/offload.hpp`** have no replacement yet:
  - In surfaces, `SurfaceHub::make`, `BrowserServer::launch` and the `RfbServer`/`RfbSurface` constructors take a `runtime::Executor&`. `proto.cpp` uses `offload` and asio coroutines.
  - In the GUI, `ui/core/application.cpp` owns the global executor, and `ui/core/async.hpp` provides `spawn` for asio awaitables. `spawn(` still appears in `application.cpp`, `session/runtime.cpp`, `session/sessions.cpp`, `settings/update_gates.cpp` and `terminal/local/local_shell.cpp`.
  - Removing them means turning surfaces into the `jthread` + sink pattern and switching GUI callers to `async`.
- **Known race.** A stopped `proto` session cancels its read pumps from another thread. That is only safe on a single-threaded executor.
- **Forwarding headers** (`exec.hpp` → `exec::which`, `time.hpp`, `tempfile.hpp`, `text.hpp`) remain only for p2p and trust callers. Those callers should include `fs.hpp`/`util.hpp` directly, and then the forwards go.
- **`bus::NodeKey`** stays in bus; it was not moved to trust.
- **Line budgets** are exceeded by feature code in several modules, notably harness (dense formatting), settings, updater, projects, p2p, surfaces, runtime and mcp (§9).

## 9. Lines per module

`wc -l` over `*.cpp *.hpp *.h *.inc *.proto`, excluding vendored code; src includes public headers.

Measured with `wc -l` on .cpp/.hpp/.h/.inc/.proto (no vendored code) at the slim2 head.

| module | src before | tests before | src after | tests after |
|---|---|---|---|---|
| libs/app_runtime | 1409 | 682 | 0 | 0 |
| libs/biscuit_ffi | 622 | 240 | 151 | 0 |
| libs/bus | 2990 | 1041 | 1264 | 181 |
| libs/contracts | 2072 | 364 | 1111 | 69 |
| libs/core | 2014 | 254 | 1456 | 354 |
| libs/harness | 20412 | 6280 | 10961 | 550 |
| libs/mcp | 3989 | 1264 | 2922 | 362 |
| libs/models | 787 | 966 | 558 | 136 |
| libs/p2p | 8285 | 2944 | 4997 | 386 |
| libs/projects | 2773 | 934 | 1485 | 195 |
| libs/remote | 4559 | 1518 | 2269 | 374 |
| libs/runtime | 4746 | 847 | 3513 | 448 |
| libs/sandbox | 4141 | 1000 | 2375 | 307 |
| libs/session | 1625 | 525 | 947 | 130 |
| libs/settings | 8094 | 2454 | 3475 | 495 |
| libs/surfaces | 15080 | 4210 | 8695 | 874 |
| libs/trust | 2692 | 722 | 1951 | 264 |
| libs/updater | 3175 | 810 | 2254 | 338 |
| libs/view | 1857 | 86 | 0 | 0 |
| GUI (cpp/app + cpp/ui) | 54,323 | 14,543 | 17,789 | 773 |
| cpp/tests | 0 | 45 | 0 | 0 |
| **total** | | **187,374** | | **74,409** |

GUI breakdown after: ui/core 2028 · ui/kit 1095 · ui/panel 1693 · ui/sandbox 558 · ui/session 3402 · ui/settings 5649 · ui/surface 1419 · ui/terminal 1927 · app 18 · ui/tests 773

