# ARCHITECTURE-SLIM: target shape of `cpp/` (branch `cpp-port/slim2`)

Status: binding for the slim2 restructuring. Owners D1–D7 (§11) implement it on their own branches.

## 1. Goal and hard constraints

- **Size.** The whole of `cpp/` must be **≤ 75,000 lines**, tests included. The measure is `wc -l` over `*.cpp *.hpp *.h *.inc *.proto`, excluding vendored code (`third_party`, `vendor`, the Rust `fork/`). At 2ae1590 it is 188,336 lines. The target budget is 73.9k (§9).
- **No feature loss.** Every subsystem and every user-visible feature survives (§7). "Smaller" means fewer layers, not fewer features.
- **Platform branches.** Every Windows, macOS and Linux `#if` branch survives. It may be rewritten or moved (§8).
- **No Rust parity.** Byte-compatibility, parity comments, "matches X byte for byte" constraints and Rust-shaped APIs (`{:?}` printing, `anyhow` chains, iced `Task` emulation) are not requirements. Delete them wherever they cost lines.
- **Tests are non-binding.** Existing tests pin the current structure, so they are deleted, not ported. Each module gets a small table-driven suite at its public boundary (§10).

## 2. Principles

1. **One pattern per concern** (§3). If a second way of doing something exists, it is a defect.
2. **Concrete classes by default.** An interface (virtual base, `std::function` port struct, type-erased registry) is allowed only when there are at least two production implementations, or when the implementation crosses a process boundary. Tests use the real class against temp dirs, loopback sockets, in-memory SQLite or a scripted child process. Mocks are not used.
3. **Data tables over class hierarchies.** Harnesses, commands, settings fields, protocol handlers, sandbox providers and theme roles are rows in one table each.
4. **Each lib's public API sits in one or two headers.** Files are split by feature, not by layer: no `types.hpp` / `error.hpp` / `ports.hpp` / `impl.hpp` quartets.
5. **The GUI talks to libs directly.** There is no view-model lib, no message ladder and no port between two features of the same binary.
6. **Delete on the way.** When an API moves, every caller migrates in the same change, and the old type, alias, shim and test go with it. The legacy names kept in `runtime/error.hpp` and `runtime/sqlite.hpp` (§4) are the only sanctioned temporaries, and D5 deletes them last.

## 3. The single pattern per concern

| Concern | The one pattern | Replaces (deleted) |
|---|---|---|
| Errors | `loa::Result<T>` = `std::expected<T, loa::Error>`, where `Error{Errc code; std::string msg}` is in `loa/runtime/error.hpp`. Create with `loa::fail(Errc::x, msg)`. Detail (paths, offsets, seq numbers) goes in `msg`. | `contracts::AdapterError`, `bus/error.hpp` (16 structs), `bus::proto` decode errors, `session/error.*`, `core::dom` Apply/Commit/Schema errors, `kit/rpc` + `omp/rpc` errors, `settings/app/error`, `settings/models/error`, `mcp/error`, `p2p/error` (`NodeError`), `remote/error`, `trust/error` (`Denied` ×10), `updater::Error` (19 kinds), `surfaces/*/error.cpp`, `sandbox` channel results, `runtime/sys_error` (folded into proc/fs), `TryRecvError` (→ `std::optional` + lag count) |
| Async (libs) | Blocking calls, plus long-lived objects that own a `std::jthread` and deliver results to a `std::function` sink on that thread. Networking reactors (asio for p2p/QUIC, libwebsockets for the browser surface) stay **inside** their lib and never appear in a public header. | `runtime/executor`, `async_util`, `asio/offload`, `thin`/`thin_impl`, `contracts/async.hpp` `Awaitable`, `models/login_updates` asio channel, `Source<T>`, `WriterFeed` plumbing types |
| Async (GUI) | `ui::async(QObject* owner, Job, Then)`: runs `Job` on `QThreadPool::globalInstance()` and posts `Then` back with `QMetaObject::invokeMethod` through a `QPointer` guard. Periodic work uses `QTimer` members, and lib sinks are marshalled with the same helper. | `Task`, `Task::Emit`, `UiOp`, `perform.hpp`, `shell/task.hpp`, `Every`/`Stream` subscriptions, `resubscribe`, `asio_bridge` |
| Persistence: files | Atomic write (`runtime/fs.hpp` `write_atomic`: temp + rename) and one text format per file. | per-lib save helpers, `SaveGeneration` counters |
| Persistence: sessions | `bus::Journal`: one class per session file covering open/create/lock, append, fsync policy, recover/truncate, meta and listing. | `journal_io`, `Store`, `JournalWriter`, `SyncPolicy` type, `Persist`/`JournalPersist`, `testkit::MemoryPersist` |
| SQLite | `runtime::Db` (`loa/runtime/db.hpp`): `Db::open` (WAL + pragmas), `migrate(steps)` driven by `user_version`, `exec`/`query` with lambda row callbacks, and `transaction`. | hand-rolled opens in `p2p/peers_db`, `trust/store`, `remote/audit`; `runtime/sqlite.hpp` (legacy, D5 deletes) |
| Processes | `runtime::Process` / `runtime::run` (`loa/runtime/proc.hpp`): argv/env/cwd, pipes, process-group or job-object kill-tree, wait with timeout. POSIX `posix_spawn` and a Windows `CreateProcessW` + job object. | `runtime/exec.hpp` `Child`/`output`/`Command`, `harness/kit/proc`, `harness/account_support/process`, `sandbox/process.*`, `mcp/transport` spawn code, `surfaces/browser/process.*`, updater ad-hoc spawns. `which`/`shell_quote`/`parse_version` move to `fs.hpp`/`util.hpp`. |
| JSON | `runtime/json.hpp` (yyjson) | — |
| TOML / YAML | toml++ and yaml-cpp (already found by `find_package` in `libs/settings`). Each settings struct declares one field table, `LOA_FIELDS(T, f1, f2…)`, that drives TOML, YAML and JSON load/save, defaults and unknown-key preservation. | hand-written `settings/app/toml.cpp`, `settings/models/yaml.cpp`, `codec.cpp`, `models_yml`, `schema.cpp`, `text_util`, `enum_names` (names come from the field table) |
| Binary wire | protobuf-lite from `.proto` (`loa_proto()`), used for `bus/proto/bus.proto` and `surfaces/proto/surface.proto`. Hand-written framing only for the RFB/yamux/QUIC protocols that are not protobuf. | hand codec `surfaces/src/proto/wire.cpp`, `runtime/proto.hpp` varint helpers (unless one caller remains) |
| Registries | One `constexpr`/static table per kind, as a `std::span<const Row>` plus `find(id)`. The harness catalog, the command table, the sandbox provider table and the p2p protocol dispatch table. | `runtime::Registry<T>`, `harness::registry` + `register_build` + `factories()`, `app::Registry`/`AREA_ORDER`/`builtin_areas`/`AreaBoot`, `mcp::Registry` port, `ProviderFactory` fn-pointer pairs |
| Ports / DI | Constructor arguments taking concrete objects (`Services&`). `std::function` is used only where behaviour really varies per row (Dialect, Command::run). | `HarnessFactory`, `HarnessAccount`, `Adapter`, `Summarizer`, `LoginStrategy`, `UrlOpener` interfaces; `SessionStore`, `Persist`, `Transport`, `Auth`, `Sessions`, `KeyStore` (×4), `Revocations`, `Probe`/`GatePorts`/`ChangelogSummarizer`, `PeerLink`, the 6 GUI ports in `routes.hpp` |
| UI composition | One `QWidget`/`QObject` class per feature, owning its state. Public methods are the actions and Qt signals are the outputs. A `Workbench` struct wires features together, and features are retained and updated in place. | `libs/view`, `TypedArea`/`AreaMsg`/`Message` ladder, `to::` structs, `Ctx`/`Thin` requests, Dirty re-render, `app/view/*` projections |
| Commands / keys | `ui::Command{id, title, QKeySequence, slash, when, run}` in one `CommandTable`. Palette, `/` popup and shortcuts read it. | 5 key types, `keymap.hpp`, `command_id.hpp`, `AreaCommand`/`CommandSpec`/`Listed`/`Slash` |
| Theme | `ui::Theme` (named roles from built-in TOML) plus `apply(QApplication&, const Theme&)`, which builds the palette and one stylesheet. | `kit/style` recipes, `kit/qt` recipes, `shell/theme`, `app/view/theme`, `surface/theme` |
| Logging | `runtime/log.hpp` | — |
| Tests | Table-driven boundary suites (§10) with one doctest binary per module, plus `cpp/tests/support` fixtures. | smoke harness, `--smoke` ctest entries, `kit_gallery`, layer tests, golden-format tests of internal codecs, test doubles living in `src/` (`harness/testing`, `core/testkit`, `bus/testkit`, `kit/testkit`) |

## 4. Runtime contracts (implemented in this commit)

Headers live in `cpp/libs/runtime/include/loa/runtime/`. `error.hpp` and `proc.hpp` are in `loa_runtime`. `db.hpp` is in `loa_runtime_sqlite`, so that only SQLite users link sqlite3.

### 4.1 `error.hpp`

```cpp
namespace loa {
enum class Errc { unknown, invalid_argument, parse, io, not_found, already_exists, permission_denied,
                  timeout, cancelled, unsupported, internal, busy, locked, closed, conflict, corrupt,
                  protocol, rejected, not_addressable, auth };
std::string_view to_string(Errc) noexcept;
struct Error { Code code; std::string msg; Error(Errc, std::string); std::string to_string() const; };
template <class T = void> using Result = std::expected<T, Error>;
std::unexpected<Error> fail(Errc, std::string);
}
```

- The proposals' codes map onto `Errc` as follows: Exists→`already_exists`, Denied→`permission_denied`, Invalid→`invalid_argument`, Auth→`auth`. Every other code keeps its own name in snake_case.
- `Error::code` is an `Errc` wrapper. It converts implicitly, so `e.code == Errc::io`, `switch (e.code)` and the legacy `e.code()` all compile.
- **Legacy surface, which D5 deletes after the other domains migrate:**
  - `ErrorCode` alias
  - the three-argument constructor
  - `cause`, `message()`, `source()`, `context()`
- **New code must not use the legacy surface.** Add context by prefixing it: `fail(e.code, "opening " + p + ": " + e.msg)`.

### 4.2 `db.hpp`

```cpp
namespace loa::runtime {
using Value = std::variant<std::nullptr_t, std::int64_t, std::string_view, std::span<const std::uint8_t>>;
class Row { bool is_null(int); std::string text(int); std::int64_t integer(int); double real(int);
            std::vector<std::uint8_t> blob(int); opt_text/opt_integer };
struct DbOptions { bool read_only=false, wal=true, foreign_keys=true; std::chrono::milliseconds busy_timeout{5000}; };
class Db {
  static Result<Db> open(const std::filesystem::path&, const DbOptions& = {});   // ":memory:" ok
  Result<int> exec(std::string_view sql, {Value...});                            // rows changed
  Result<>    script(std::string_view sql);                                       // multi-statement
  Result<>    query(std::string_view sql, {Value...}, each);  // each(const Row&) -> void | bool | Result<>
  Result<>    migrate(std::span<const std::string_view> steps); // user_version i -> i+1, one tx per step
  Result<>    transaction(body);                                // BEGIN IMMEDIATE / COMMIT / ROLLBACK
  std::int64_t last_insert_id() const; int changes() const; sqlite3* handle() const;
};
}
```

- **Error mapping:** BUSY→`busy`, LOCKED→`locked`, CONSTRAINT→`conflict`, CORRUPT/NOTADB→`corrupt`, PERM/READONLY/AUTH→`permission_denied`.
- **Migrations:** a store keeps its schema as `static constexpr std::string_view steps[]` and only ever appends steps. A database newer than the binary returns `corrupt`.
- **Users:** trust grants, p2p peers, remote audit. Bus journals stay files.

### 4.3 `proc.hpp`

```cpp
namespace loa::runtime {
enum class Stdio { null, pipe, inherit };
struct ProcSpec { std::filesystem::path program; std::vector<std::string> args;
                  std::vector<std::pair<std::string,std::string>> env; std::vector<std::string> env_remove;
                  bool inherit_env = true; std::optional<std::filesystem::path> cwd;
                  Stdio in = Stdio::null, out = Stdio::pipe, err = Stdio::pipe; };
struct Exit { std::optional<int> code; int signal; bool ok() const; std::string to_string() const; };
class Process {
  static Result<Process> spawn(const ProcSpec&);      // PATH search uses the child's PATH override
  Result<std::size_t> write(std::string_view); void close_in();
  Result<std::size_t> read_out(std::span<char>); Result<std::size_t> read_err(std::span<char>);  // 0 = EOF
  std::intptr_t out_handle() const; std::intptr_t err_handle() const;   // fd / HANDLE for reactors
  Result<Exit> wait(std::optional<ms> timeout = {});   // timeout -> Errc::timeout, child keeps running
  std::optional<Exit> try_wait(); void terminate(); void kill_tree();
  ~Process();                                          // kill_tree + reap if not waited
};
Result<ProcOutput> run(ProcSpec, std::string_view input = {}, std::optional<ms> timeout = {});
}
```

- **POSIX.** The child gets its own process group, default signal dispositions and an empty mask. `ETXTBSY` is retried. SIGPIPE is suppressed on write.
- **Windows.** `CreateProcessW` is called with a sorted UTF-16 environment block, MSVC argv quoting and `CREATE_NO_WINDOW`. The child starts suspended inside a kill-on-close job object.
- **Transports built on this.** Harness JSON-lines/JSON-RPC, MCP stdio, the sandbox process provider, the updater and CLI probes read `out_handle()` from their own thread.

## 5. Module layout and public API

The dependency order is strict and has no cycles:

```text
runtime → core → contracts → bus → session → models → harness
runtime → settings → (projects, updater, mcp) ; trust → p2p ; sandbox, remote → mcp ; surfaces → mcp, contracts
ui → every lib ; app → ui
```

Line figures are the budget (src/tests). §9 has the totals.

### 5.1 `libs/runtime` (D5): 2.3k/0.5k
`error`, `db`, `proc`, `fs` (fs + gitignore walker + tempfile + `which` + `write_atomic`), `json`, `log`, `diff` (Myers + unified/split hunks only), `util` (semver, time, text, utf8, `shell_quote`, `parse_version`).
Deleted: `executor`, `async_util`, `asio/offload`, `thin*`, `registry`, `enum_names`, `toml_fwd`, `sys_error`, `fd` (folded into proc), `exec` (into proc), `sqlite.hpp` (into db), `proto` varints (unless needed), `ssh` (moves to remote), `text_utf8` (into util).

### 5.2 `libs/core` (D1): 1.6k/0.35k
`value`, `dom` (with patch, sink and writer folded in), `rewind`, `xml` (export), `schema` (the only schema; `attr::` trimmed to attributes that are read), `base64`. `testkit` moves to `tests/`.

### 5.3 `libs/contracts` (D1): 1.0k/0.1k
Value types only, no virtuals. `harness.hpp` holds the harness value, the dialect and session types. `surface.hpp` holds the surface descriptors used by surfaces, mcp and ui. `tools.hpp` holds `ToolSpec` (JSON schema plus a `std::function` run) without the `args::` serde layer. `account.hpp` holds `AccountOps` and the login channel values.

```cpp
namespace loa::contracts {
struct Traits { bool native_import, oneshot, subagents; /* ... */ };
struct HarnessMeta { std::string_view id, label, icon, program; Traits traits; };
enum class Mode { start, resume, fork };
struct SessionConfig { std::string harness, model, mode, effort, access; std::filesystem::path cwd;
                       std::optional<std::string> native_id; std::vector<McpServer> mcp; /* ... */ };
struct Caps { bool interrupt, answer, set_model, set_mode, set_effort, compact, subagents, list_models, fork; };
enum class Wire { json_lines, json_rpc, http_sse };
struct Launch { runtime::ProcSpec proc; Wire wire; std::optional<std::string> base_url; };
using Command = std::variant<Prompt, Interrupt, Answer, SetModel, SetMode, SetEffort, Compact, SubagentSend>;
using Event   = std::variant<TextDelta, ThinkingDelta, ToolOpen, ToolUpdate, ToolClose, DecisionAsk,
                             Usage, TurnEnd, Failure, NativeId, SubagentEvent>;
using Emit    = std::function<void(Event)>;
struct Dialect {                                            // per-harness behaviour, all the engine needs
  std::function<Result<Launch>(const SessionConfig&, Mode)> launch;
  std::function<Result<std::vector<json::Value>>(const Command&)> encode;  // 0..n frames
  std::function<void(const json::Value&, const Emit&)> decode;            // native frame -> events
  Caps caps;                                                // ops not in caps -> Errc::unsupported, once, in Engine
};
struct AccountOps { std::function<Result<AccountStatus>()> status; std::function<Result<>(LoginChannel&)> login;
                    std::function<Result<>()> logout; std::function<Result<std::vector<Model>>()> models; };
struct NativeOps  { std::function<Result<std::vector<NativeSession>>(const fs::path&)> list;
                    std::function<Result<core::Dom>(const NativeSession&)> import;
                    std::function<Result<>(const core::Dom&, const fs::path&)> export_; };
struct Harness { HarnessMeta meta; std::function<Dialect(const Env&)> dialect; AccountOps account;
                 std::optional<NativeOps> native; };
}
```

### 5.4 `libs/bus` (D1): 1.9k/0.5k
`bus.hpp/.cpp` contains `Bus` (live subscribers with lag counts), the queue folded in, and `SessionWriter`. `journal.hpp/.cpp` contains `Journal`. `proto/bus.proto` stays, with `NodeKey` moving to trust.

```cpp
namespace loa::bus {
enum class Sync { none, batch, every_frame };
class Journal {
 public:
  static Result<Journal> create(const fs::path& dir, const SessionMeta&, Sync = Sync::batch);
  static Result<Journal> open(const fs::path& dir, Sync = Sync::batch);   // locks; recovers torn tail
  Result<> append(std::span<const Frame>);
  Result<std::vector<Frame>> read(std::uint64_t from_seq = 0) const;
  Result<> truncate(std::uint64_t seq);                                    // rewind
  const SessionMeta& meta() const;  Result<> set_meta(const SessionMeta&);   // parent/fork links, title
  static Result<std::vector<SessionMeta>> list(const fs::path& root);
};
class SessionWriter { public: SessionWriter(Journal* journal /* null = memory only */, Bus&, SessionId);
                      Result<> apply(core::Patch); /* ... */ };
using Authorize = std::function<bool(const Owner&)>;
}
```

### 5.5 `libs/session` (D1): 1.0k/0.25k
`session.hpp/.cpp`: `Library` (list, create, open, fork, rewind, compact, delete) on `bus::Journal`, plus `PlanGate` and `TurnHooks` (rules files and Advisor review) as members.

### 5.6 `libs/models` (D1): 0.45k/0.15k
`service.cpp` covers providers, catalog, role assignment, sign-in through `Harness::account`, and settings save via `settings`. The duplicate probe code and `Parts` pimpl are deleted.

### 5.7 `libs/harness` (D1): 11.0k/2.0k

```text
engine/engine.cpp     Engine: turn state machine, DOM writer (ex kit/mapper, session_util, residual), decisions, ledger
engine/transport.cpp  JSON-lines + JSON-RPC 2.0 + HTTP/SSE client over runtime::Process (one stack)
engine/account.cpp    CLI login/probe/configdoc/opener (ex account_support; Win/mac/Linux opener branches)
engine/catalog.cpp    std::span<const Harness> catalog(); const Harness* find(std::string_view)
engine/native.cpp     shared native import/export walker
engine/summarize.cpp  summarize(const Harness&, ...) on the omp oneshot path (ex Summarizer port)
omp/ omp2/ claude/ codex/ opencode/ acp/   one dialect file + native.cpp where supported
```

```cpp
namespace loa::harness {
class Engine {                                   // the only session implementation ("HarnessSession")
 public:
  static Result<std::unique_ptr<Engine>> start(const contracts::Harness&, const contracts::SessionConfig&,
                                               contracts::Mode, bus::SessionWriter&);
  Result<> send(contracts::Command);              // Busy while a turn runs unless queued
  Result<> interrupt();  Result<> answer(DecisionId, Answer);
  SessionState state() const;  Result<> wait_idle(std::optional<ms>);  void shutdown();
  const contracts::Caps& caps() const;
};
using HarnessSession = Engine;
std::span<const contracts::Harness> catalog();   // the one registry; app/ui iterate it
}
```

`testing/scripted` moves to `tests/support`: a scripted `Dialect` plus DOM assertions.

### 5.8 `libs/settings` (D2): 2.6k/0.5k
- `settings.hpp/.cpp`: all app and model structs with their `LOA_FIELDS` tables, plus validation.
- `store.cpp`: atomic file store with mtime watch and reload callback.
- `models.cpp`: models.yml, selector, keys and login config.
- `workflows.cpp`

The `app/` vs `models/` split goes, as do `rpc_channel` and the parsers. `projects.cpp` moves to projects and `updates.cpp` moves to updater.

### 5.9 `libs/updater` (D2): 1.2k/0.25k
`updater.hpp/.cpp` handles feeds, check, download, sha256 + signature verify, stage, swap between turns and rollback. The gates (tool schemas, session format, config schema, RPC protocol, contract failures, LLM changelog review) are one table of `std::function` rows. The Win/mac/Linux apply branches are kept.

### 5.10 `libs/projects` (D2): 1.05k/0.2k
`projects.hpp/.cpp` covers projects, folder links (`.omgui`), session include/exclude, a debounced digest rebuild on one worker thread, search/read tools and context injection.

### 5.11 `libs/trust` (D3): 1.35k/0.25k
- `key.cpp`: device keypair and NodeKey. Keychain branches are kept: macOS Security, Windows DPAPI/CredMan, Linux libsecret, and a file fallback, all as `#if` inside one class.
- `token.cpp`: biscuit issue, verify, attenuate, renew, extend, reshare and revoke, plus scopes. It contains a private throwing wrapper over `loa_biscuit.h`; the old `libs/biscuit_ffi` C++ lib is deleted while the Rust crate stays.
- `store.cpp`: grants and revocations on `Db`.

### 5.12 `libs/p2p` (D3): 4.2k/0.8k
- `node.cpp`: a thin facade of about 250 lines that owns the parts and routes by ALPN/protocol id through a dispatch table.
- `transport.cpp`: concrete QUIC (ngtcp2), with relay and TCP+TLS fallback.
- `mux.cpp`: yamux.
- `wire.cpp`: table-driven frames.
- `discovery.cpp`: mDNS and Tailscale.
- `protocols.cpp`: control, session mirror, projection, folder sync, host and extra, as rows of `{id, handler}`.
- `peers.cpp`: on `Db`.

### 5.13 `libs/sandbox` (D4): 2.1k/0.4k
- `sandbox.cpp`: service, client and runs.
- `provider.cpp`: a provider table with process, OS isolation (Linux namespaces, macOS sandbox-exec, Windows job/AppContainer branches), VM (`LOA_SANDBOX_VM`), docker/firecracker/ssh/peer rows and ovnfs (`LOA_SANDBOX_OVNFS`).
- `sync.cpp`: workspace shared/copied.
- `proto.cpp`
- `stub/main.cpp`: kept, including its Windows half.

The process provider uses `runtime::Process`.

### 5.14 `libs/remote` (D4): 1.95k/0.35k
- `hosts.cpp`: ssh config, resolve, known_hosts, agent socket.
- `ssh.cpp`: libssh connection, exec, pty, sftp and port forwards.
- `service.cpp`: remote_bash/remote_file tools, limits, cancel, and the MCP server.
- `audit.cpp`: on `Db`.

### 5.15 `libs/mcp` (D5): 1.95k/0.35k
- `spec.cpp`: spec, import from Claude/Cursor/Codex, tool filter, central config→session conversion with one `to/from` pair.
- `client.cpp`: JSON-RPC over stdio (`runtime::Process`) and streamable HTTP, handshake, backoff supervisor.
- `manager.cpp`: server set plus the bridge/toolkit (omp tools to other harnesses), httpd and host_tools merged in.

### 5.16 `libs/surfaces` (D6): 5.1k/0.9k
- `hub.cpp`: `SurfaceHub` (open URL/file/VM/URI, declared MCP surfaces, DOM tools, video endpoint), with a generic `FnTool` and no per-surface errors.
- `browser.cpp`: CDP over libwebsockets, Chrome launch via `Process`, and the Linux x11/xvfb branches.
- `vnc.cpp`: RFB, keysym table and input.
- `video.cpp`: openh264, under `LOA_SURFACES_REMOTE_VIDEO`.
- `docs.cpp`: one zip+XML walker for docx/xlsx/pptx, plus pdf (QtPdf), images and raster.
- `proto.cpp`: `surface.proto` via protobuf-lite, with mailbox/fragment/transport/viewer and no `pumps` layer.
- `pixels.cpp`, `feed.cpp`: merged into hub/proto where they are single-use.

### 5.17 GUI: `ui/` + `app/` (D7): 21.65k/3.35k
There is one `loa_ui` library with a directory per feature. `app/` contains only `main.cpp`.

| Dir | Files | src/tests |
|---|---|---|
| `ui/kit` | `theme`, `widgets` (form, popover, virtual_list with heights, toggler, screen), `text` (fuzzy, utf8), `icons` | 1.8k/0.2k |
| `ui/core` | `workbench.hpp`, `async.hpp`, `commands.{hpp,cpp}`, `main_window.cpp` (frame, sidebar, right panel, overlays), `windows.cpp` (detached transcripts), `application.cpp` (boot, services, workspace persist/restore, shutdown, theme watch), `notifier.cpp` (libnotify on Linux), `usage.cpp` | 3.5k/0.55k |
| `ui/session` | `runtime.cpp` (`SessionRuntime`, ex `app_runtime` + harness area, keeps the `_WIN32` branch), `sessions.cpp` (list, tree, branch, plan, transfer, subagents, hooks, role queue), `composer.cpp`, `transcript.cpp`, `prose.cpp` (md4c), `decisions.cpp` | 6.2k/1.0k |
| `ui/panel` | `diff.cpp`, `files.cpp`, `session_tree.cpp`, `agents_pane.cpp`, `tools.cpp` (catalog, MCP servers, import, hosts, peers tab, remote tools, listing) | 2.5k/0.35k |
| `ui/settings` | `models.cpp`, `projects.cpp`, `agents.cpp`, `workflows.cpp`, `updates.cpp` (with update gates), `peers.cpp` (pairing, folder, remote, peer sessions) | 4.35k/0.5k |
| `ui/surface` | `surface.cpp`, `decode.cpp`, `keys.cpp` | 1.6k/0.2k |
| `ui/terminal` | `emulator.cpp` (libvterm), `terminal.cpp` (view, input, palette, runner, ssh), `local_shell.cpp` (POSIX + Win32) | 1.25k/0.25k |
| `ui/sandbox` | `sandbox.cpp` | 0.45k/0 |
| `tests/support` | GUI fixture | –/0.3k |

```cpp
namespace loa::ui {
struct Services {                       // concrete lib objects, built once in application.cpp
  settings::Store& settings; session::Library& library; bus::Bus& bus; models::Service& models;
  projects::Service& projects; mcp::Manager& mcp; remote::Service& remote; sandbox::Service& sandbox;
  surfaces::SurfaceHub& surfaces; p2p::Node& node; trust::Store& grants; updater::Updater& updater;
  std::span<const contracts::Harness> harnesses;            // = harness::catalog()
};
struct Workbench {                      // passed to every feature ctor; non-owning
  Services& services; SessionRuntime& runtime; CommandTable& commands; MainWindow* window;
  Sessions* sessions; Composer* composer; Transcript* transcript; Decisions* decisions;
  Panel* panel; SettingsHost* settings; Terminals* terminals; Surfaces* surfaces;
};
class SessionRuntime : public QObject { Q_OBJECT
 public:
  Result<SessionId> start(const contracts::SessionConfig&); Result<> open(SessionId); Result<> resume(SessionId);
  Result<> send(SessionId, contracts::Command); Result<> interrupt(SessionId); Result<> close(SessionId);
  Result<> set_access(SessionId, Access);
  std::vector<std::function<void(SessionId, contracts::Command&)>> before_send;   // hooks lists
  std::vector<std::function<void(contracts::SessionConfig&)>>      contribute;
 signals:
  void sessionEvent(const SessionEvent&); void feed(SessionId, const Feed&); void completed(SessionId, const Completion&);
};
template <class Job, class Then> void async(QObject* owner, Job job, Then then);
struct Command { QString id, title; QKeySequence keys; QString slash; std::function<bool()> when; std::function<void()> run; };
void report(QStringView what, const loa::Error&);           // toast
}
```

**What the GUI consumes from libs.**

| Lib | API |
|---|---|
| harness | `catalog()`, `Engine` (via `SessionRuntime`) |
| bus | `Bus` subscribe, `Journal::list` |
| session | `Library` |
| models | `Service` |
| settings | `Store` (`edit`, `watch`) |
| projects | `Service` |
| mcp | `Manager`, `import` |
| remote | `Service`, `hosts` |
| sandbox | `Service` |
| surfaces | `SurfaceHub`, proto viewer |
| p2p | `Node` (pair, peers, remote sessions, folders) |
| trust | `Store` |
| updater | `Updater` |
| runtime | `diff`, `fs` walker |

Deleted: `libs/view` (with `api.txt` and `tools/api_listing`), `libs/app_runtime`, `app/src/areas/**`, `app/src/adapters/**` (each folds into its feature file), `app/src/view/**`, `ui/shell` (into `ui/core`), the smoke files, `kit_gallery` and `layout_lint`.

## 6. Cross-cutting rules for code

- **Header-only templates** only where they are generic (`Db::query`, `ui::async`). Otherwise the declaration goes in the header and the definition in the `.cpp`.
- **No pimpl** unless a header would otherwise pull in a heavy third-party header (Qt private, ngtcp2, libssh).
- **No `detail::` namespaces in public headers.** Private helpers live in an anonymous namespace in the `.cpp`.
- **Comments state invariants and platform reasons.** No parity comments and no history.

## 7. Feature-survival table

Every feature named in featuremap-1/2/3 and the three proposals, with its new home.

| Feature | New home |
|---|---|
| Session DOM, patches, schema v1, value, XML export, base64 | `core` |
| Rewind (DOM and journal truncate) | `core/rewind` + `bus::Journal::truncate` |
| Journal file (LOAJRNL): snapshots, durability, crash recovery, torn-tail truncate, locking, parent/fork links | `bus::Journal` |
| Live pub/sub with lag detection; single writer per session | `bus::Bus`, `SessionWriter` |
| Protobuf bus frames | `bus/proto/bus.proto` |
| NodeKey (ed25519) | `trust/key` |
| Session library: create/open/fork/rewind/compact/delete | `session::Library` |
| Plan mode (PlanGate) | `session` |
| Turn hooks: rules files, Advisor review | `session` + `harness::summarize` |
| Start/resume/fork, send, queue, interrupt, decisions/answers, wait_idle, shutdown | `harness::Engine` |
| set model/mode/effort, list models, compact, subagent transcripts + messaging | `Engine` + per-dialect `Caps` |
| omp RPC mode, launch validation, OAuth, oneshot | `harness/omp` |
| omp approval modes | catalog data rows |
| omp2 wire | `harness/omp2` |
| Claude Code CLI driver, MCP bridge config, account | `harness/claude` |
| Codex app-server, rollout import | `harness/codex` |
| opencode HTTP client + SSE events | `harness/opencode` via `transport` http_sse |
| ACP host (opencode-acp, gemini) | `harness/acp` + catalog rows |
| Native session list/import/export/history (omp, claude, codex, opencode); residual lossless round trip | `NativeOps` per harness + `engine/native.cpp` |
| Login/logout/status, config docs, URL opener (Win/mac/Linux) | `engine/account.cpp` + `AccountOps` |
| Summarizer (titles, compaction, Advisor) | `harness::summarize` |
| Model settings: providers, login, OAuth, catalog, role assign, workflows, no stored key values | `models` + `settings/models` |
| App config `config.toml` with live reload, unknown-key preservation, validation | `settings` |
| models.yml, selector, API keys, login config, agents | `settings/models.cpp` |
| Workflows | `settings/workflows.cpp` + `ui/settings/workflows.cpp` |
| MCP server table, project settings, update channel prefs | `settings` field tables |
| MCP client: stdio and streamable HTTP, handshake, supervisor/backoff, tool filter, project filtering | `mcp/client`, `mcp/manager` |
| MCP import from Claude/Cursor/Codex | `mcp/spec` |
| MCP bridge/toolkit (omp tools to other harnesses), central, httpd, host_tools | `mcp/manager` |
| Remote: ssh config/hosts/resolve, known_hosts, agent auth | `remote/hosts` |
| Remote: exec, pty, sftp, ports | `remote/ssh` |
| Remote: remote_bash/remote_file tools, limits, cancel, MCP server | `remote/service` |
| Remote: audit log | `remote/audit` on `Db` |
| Sandbox: process, OS-isolation, VM, docker, firecracker, ssh and peer providers; run tracking | `sandbox/provider`, `sandbox` |
| Sandbox: workspace sync (shared/copied), stub binary + proto, ovnfs | `sandbox/sync`, `stub/`, `proto` |
| Surfaces: hub (URL/file/VM/URI, declared MCP surfaces, DOM tools) | `surfaces/hub` |
| Surfaces: browser (CDP, Chrome, xvfb/x11) | `surfaces/browser` |
| Surfaces: VNC with input | `surfaces/vnc` |
| Surfaces: video (openh264) | `surfaces/video` |
| Surfaces: docx/xlsx/pptx/pdf/images viewers | `surfaces/docs` |
| Surfaces: surface protocol, framing, datagrams, feed, pixels | `surfaces/proto` |
| Updater: feeds, check, download, verify, stage, swap between turns, rollback, pins/holds | `updater` |
| Updater gates (tool schemas, session format, config schema, RPC protocol, contract failures, LLM changelog review) | `updater` gate table |
| Projects: grouping, CRUD, `.omgui` folder links, include/exclude, digest rebuild, search/read tools, context injection | `projects` |
| Trust: biscuit grants (issue/renew/extend/reshare/revoke), scopes, verifier, grant store, keychain | `trust` |
| P2P: mDNS and Tailscale discovery; QUIC, relay and TCP+TLS fallback; yamux; ALPN routing | `p2p/{discovery,transport,mux}` |
| P2P: control, session mirror, projection, folder, host and extra protocols; peer DB; presence; grant renewal | `p2p/protocols`, `p2p/peers`, `node` |
| Runtime: exec/probe, fs walk + gitignore, tempfile, diff, json, log, semver, time, text, kvm probe | `runtime` |
| GUI: frame, sidebar (machines, projects, sessions), resizable right panel, overlays | `ui/core/main_window` |
| GUI: Ctrl+K palette, keymap, slash commands | `ui/core/commands` |
| GUI: detached transcript windows, workspace save/restore, theme watch, clipboard image paste | `ui/core` |
| GUI: desktop notifications (libnotify) | `ui/core/notifier` |
| GUI: usage/spend window | `ui/core/usage` |
| GUI: transcript (rows, call groups, selection, md4c prose) | `ui/session/transcript`, `prose` |
| GUI: composer (editor, highlight, `/` and `@` popups, pickers, queue, undo, history, working indicator) | `ui/session/composer` |
| GUI: decision cards (approval, question, plan, form), unattended timeouts, shortcuts, notifications | `ui/session/decisions` |
| GUI: harness choice, access modes, resume | `ui/session/runtime` |
| GUI: sessions list/tree/branch/plan/transfer/subagent strip/role queue | `ui/session/sessions` |
| GUI: diff (unified/split, folds), lazy file tree, session tree, agents/jobs pane | `ui/panel` |
| GUI: tools page (catalog, MCP servers, import, hosts, peers tab, remote tools) | `ui/panel/tools` |
| GUI: settings for models (picker, sign-in), projects (create, activate, forget, summarizer), agents, workflows, updates, peers (pairing, folder, remote) | `ui/settings/*` |
| GUI: surface tab/panel/picker/runner, framebuffer decode, geometry, latency, keys, remote video | `ui/surface` |
| GUI: terminal (libvterm, local shell, SSH, scrollback, selection, palette) | `ui/terminal` |
| GUI: sandbox page and VM toggle | `ui/sandbox` |
| GUI: themes (builtin, system dark via Qt and `LOA_KIT_DBUS`), fonts, Lucide icons, schema forms, popovers, virtual list, fuzzy match | `ui/kit` |
| `loa-qt --smoke <screen>` | `screens_test`, which opens every screen offscreen |
| `api.txt` API gate | dropped; it was a guard on the deleted `libs/view` and not a user feature |

## 8. Platform-branch inventory

At 2ae1590, files with `_WIN32`/`__APPLE__`/`__linux__` branches. The per-directory figure is the number of branch directive lines.

| Area | Branch lines | Files |
|---|---|---|
| surfaces | 17 | browser `chrome/server/x11/xvfb`, `hub/service` |
| trust | 16 | `keystore`, `os_keychain`, `scope` |
| ui/terminal | 12 | `local_shell`, `input`, `view` |
| sandbox | 9 | `isolation`, `providers`, `sync`, `vm`, `stub/main` |
| harness | 9 | `account_support/opener`, `acp/host` |
| runtime | 8 | `exec` (+ new `proc`) |
| remote | 5 | `agent`, `config`, `connection`, `service` |
| ui/session | 4 | composer `input`/`view` |
| updater | 4 | `service`, `stage` |
| app | 4 | `adapters/notifier`, `areas/tools`, `workspace` |
| ui/shell | 2 | `keymap`, `view` |
| mcp | 2 | `transport` |
| app_runtime | 2 | `session` |
| ui/surface | 1 | `keys` |

Feature macros: `LOA_SURFACES_REMOTE_VIDEO` (19), `LOA_REMOTE_VIDEO` (13), `LOA_SANDBOX_VM` (6), `LOA_KIT_DBUS` (5), `LOA_SANDBOX_OVNFS` (4).

Rule: each branch moves with its code into the new file listed in §5, and is never deleted. Process-spawn branches (`exec`, `mcp/transport`, `acp/host`, the sandbox process provider, browser process) collapse into the two branches in `runtime/proc.cpp`. Each domain's PR description lists its moved branches, as `old file:line → new file`.

## 9. Line budget (`wc -l`, .cpp/.hpp/.h/.inc/.proto)

| Module | Now src/tests | Target src | Target tests | Target total | Domain |
|---|---|---|---|---|---|
| runtime | 4,746 / 847 | 2,300 | 500 | 2,800 | D5 |
| core | 2,014 / 254 | 1,600 | 350 | 1,950 | D1 |
| contracts | 2,072 / 364 | 1,000 | 100 | 1,100 | D1 |
| bus | 2,990 / 1,041 | 1,900 | 500 | 2,400 | D1 |
| session | 1,625 / 525 | 1,000 | 250 | 1,250 | D1 |
| models | 787 / 966 | 450 | 150 | 600 | D1 |
| harness | 20,412 / 6,280 | 11,000 | 2,000 | 13,000 | D1 |
| settings | 8,094 / 2,454 | 2,600 | 500 | 3,100 | D2 |
| updater | 3,175 / 810 | 1,200 | 250 | 1,450 | D2 |
| projects | 2,773 / 934 | 1,050 | 200 | 1,250 | D2 |
| p2p | 8,285 / 2,944 | 4,200 | 800 | 5,000 | D3 |
| trust (+biscuit_ffi) | 3,314 / 962 | 1,350 | 250 | 1,600 | D3 |
| sandbox | 4,141 / 1,000 | 2,100 | 400 | 2,500 | D4 |
| remote | 4,559 / 1,518 | 1,950 | 350 | 2,300 | D4 |
| mcp | 3,989 / 1,264 | 1,950 | 350 | 2,300 | D5 |
| surfaces | 15,080 / 4,210 | 5,100 | 900 | 6,000 | D6 |
| ui + app (+view, app_runtime) | 57,589 / 15,311 | 21,650 | 3,350 | 25,000 | D7 |
| root `cpp/tests` (support fixtures for libs) | 45 / 0 | 0 | 300 | 300 | D5 |
| **Total** | **~150k / ~38k** | **62,400** | **11,500** | **73,900** | |

Rows by domain:

| Domain | Rows | Total |
|---|---|---|
| D1 | core, contracts, bus, session, models, harness | 20.3k |
| D2 | settings, updater, projects | 5.8k |
| D3 | p2p, trust | 6.6k |
| D4 | sandbox, remote | 4.8k |
| D5 | runtime, mcp, root | 5.4k |
| D6 | surfaces | 6.0k |
| D7 | ui + app | 25.0k |

Rules:
- A domain may trade lines between its own rows.
- Trades between domains go through Main.
- **Overshoot gate:** when a domain lands, `find cpp \( -name "*.cpp" -o -name "*.hpp" -o -name "*.h" -o -name "*.inc" -o -name "*.proto" \) | xargs wc -l` (vendored dirs excluded) must show its rows at or under budget. The tree total must stay ≤ 75,000. 1,100 lines of slack are left for integration.

## 10. Test policy

- **One doctest binary per module** (`loa_add_test`), each holding about 3–6 files of boundary tests. Tests call only public headers.
- **Table-driven.** A test is a `struct Case {name, input, expected}` array and one loop with `SUBCASE(c.name)`. A new behaviour adds a row, not a new test function.
- **No doubles in `src/`.** Shared fixtures live in `cpp/tests/support/` (libs, 300 lines) and `cpp/ui/tests/support/` (GUI, 300 lines):
  - `TempDir`
  - `ScriptedChild`: a tiny binary that echoes, sleeps, exits N, or replays a JSONL script. It drives the proc, harness transport, mcp stdio and sandbox tests.
  - `ScriptedDialect`: the harness test fixture, ex `harness/testing`.
  - a loopback node pair (p2p)
  - an OOXML sample corpus (generated in-test, no binary blobs)
  - an in-memory `Db`
  - the GUI `Fixture`: offscreen `QApplication`, temp HOME/config, `Workbench` over real libs plus `ScriptedDialect`, and `drain()`
- **Golden data only at real external boundaries:** recorded native harness event streams, recorded RFB/CDP exchanges, OOXML documents, journal bytes for recovery cases. Internal codecs are never pinned.
- **Platform cases** are rows guarded by `#if` in the same table (Windows quoting, macOS meta key, Linux namespaces). Unsupported rows `SKIP` with a reason.

What each suite covers:

| Module | Boundary cases (one table each) |
|---|---|
| runtime | proc (spawn, exit code, signal, env override, PATH override, cwd, stdin feed, timeout kill-tree, Windows quoting); db (open/migrate/newer-version/constraint→conflict/transaction rollback); gitignore match table; diff golden table; json round trip |
| core | patch sequences → DOM; rewind → DOM equality; XML render; schema violations |
| bus | journal matrix (clean, torn tail, corrupt header, wrong version, seq gap); lock contention; fork/parent links; lagging subscriber; proto round trip |
| contracts/catalog | every catalog row has a dialect, meta and declared caps |
| session | library create/open/fork/rewind/compact/delete; plan gate; hooks |
| models | catalog per harness from scripted `AccountOps`; role assign persisted |
| harness engine | scripted dialect × event scripts: turn lifecycle, busy, queue, interrupt mid-turn, decision answer, compaction, subagent, unsupported op, child crash → `io` |
| harness adapters | per harness, recorded native stream → expected DOM XML; `import(export(dom)) == dom` where native ops exist; launch spec table |
| settings | load/save round trip over all field types; unknown-key preservation; reload on change; models.yml cases |
| updater | version/feed table; signature good/bad; stage + swap + rollback in temp root; gate table |
| projects | CRUD, include/exclude, digest debounce, search |
| trust | issue/verify/attenuate/expire/renew/revoke table; key persistence (file fallback); store CRUD |
| p2p | two in-process nodes: pair, direct, relay, TCP fallback; one request/response table per protocol; peers persisted; mDNS parse table |
| sandbox | each provider runs `echo` and enforces limits (skip when unsupported); sync round trip; stub protocol table |
| remote | config/resolve table; known_hosts accept/reject/changed; exec/sftp against local sshd when present, else skip; audit rows |
| mcp | spec/import table; stdio client against `ScriptedChild`; manager list/call; HTTP transport against an in-process server |
| surfaces | hub routing; docs golden per format; VNC handshake/input vs a fake RFB server; CDP vs a stub; proto round trip |
| GUI | `screens_test` (every command id and screen opens offscreen, replacing `--smoke`); runtime lifecycle table; composer; transcript patch → rows; decisions per card kind; settings action → config/lib effect; diff/fold; terminal key table; surface decode/keys |

## 11. Domains and dependencies

Each domain lands on its own branch off `cpp-port/slim2`. Lib domains never edit `cpp/app` or `cpp/ui`. D7 adapts the GUI to the new lib APIs at integration, and until then the GUI keeps building against legacy names where the domain left them.

| Domain | Scope | Depends on | Delivers to others |
|---|---|---|---|
| D0 (this commit) | `runtime/{error,db,proc}`, this document | — | the contracts in §4 |
| D1 harness-core | core, contracts, bus, session, models, harness | D0 | `contracts::Harness/Dialect`, `harness::Engine` + `catalog()`, `bus::Journal`, `session::Library` |
| D2 | settings, updater, projects | D0 | `settings::Store` + field tables (consumed by mcp, remote, models, ui) |
| D3 | p2p, trust, biscuit_ffi | D0; D1 (`bus` frames for session mirroring), D2 (settings) | `p2p::Node`, `trust::Store` |
| D4 | sandbox, remote | D0; D2 | `sandbox::Service`, `remote::Service` |
| D5 | mcp, remaining runtime (diff, gitignore, fs, util, legacy deletion), `cpp/tests/support` | D0; D2 (spec config) | `mcp::Manager`; removes legacy `ErrorCode`/`sqlite.hpp`/`exec.hpp` **last**, after D1–D4 and D6 land |
| D6 | surfaces | D0; D5 (mcp surface) | `surfaces::SurfaceHub` |
| D7 | ui/*, app, libs/view, libs/app_runtime | D1–D6 APIs | `loa-qt`, `screens_test` |

**Order.**
1. D0, then D1–D6 in parallel, where each lib domain builds and tests only its own targets plus dependants among the libs.
2. D7 integrates against the landed APIs.
3. D5 deletes the legacy runtime names.
4. Main runs the full build, `ctest` and the LOC gate.

**Interface freeze.** §4 is frozen. Changes to §5.3, §5.4 and §5.7 (D1 APIs consumed by D7), or to any other cross-domain header, need a one-line note to Main and to the consuming domain before landing.
