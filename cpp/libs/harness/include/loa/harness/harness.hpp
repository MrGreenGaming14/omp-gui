#pragma once

// Harnesses: one catalog row per coding agent (omp, Claude Code, Codex, opencode, ACP agents,
// omp2) and `Engine`, the one session implementation that runs any of them. A row's `Dialect`
// is everything harness-specific: how to launch it, the handshake, how commands are sent and
// how its frames become DOM writes.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "loa/contracts/account.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/core/dom.hpp"
#include "loa/runtime/json.hpp"

namespace loa::harness {

using Json = runtime::json::Value;
using ms = std::chrono::milliseconds;
class Engine;

// The envelope of json_lines harnesses (omp, Claude Code). Unset members mean JSON-RPC 2.0.
struct Framing {
    std::function<Json(const Json& id, std::string_view method, Json params)> request;
    // The `(id, result)` of a response frame; `nullopt` for any other frame.
    std::function<std::optional<std::pair<std::string, Result<Json>>>(const Json&)> response;
    // Pre-processing of every parsed line (chunk reassembly); `nullopt` drops it.
    std::function<std::optional<Json>(Json)> unwrap;
    // JSON-RPC: write the `"jsonrpc":"2.0"` member (codex omits it).
    bool jsonrpc_header = true;
    // Also decode responses, in read order (ACP's mapper tracks its requests).
    bool forward_responses = false;
};

// Per-session behaviour of one harness; a fresh one per session (lambdas share its state).
// The engine serializes every call into the dialect.
struct Dialect {
    // The process to run (`proc.program` empty: connect to `base_url` only).
    std::function<Result<contracts::Launch>(const contracts::SessionConfig&, contracts::Mode, const core::Dom&)> launch;
    // After the transport is up: handshake, then insert the `<session>` root (start) or adopt
    // `dom` (resume, fork).
    std::function<Result<>(Engine&, contracts::Mode, const core::Dom&)> open;
    std::function<Result<>(Engine&, const contracts::Command&)> send;
    // One inbound frame that isn't a response (notification, server request, SSE event).
    std::function<void(Engine&, Json)> decode;
    // The harness went away; close the open turn.
    std::function<void(Engine&, const Error&)> closed;
    // The session state as the dialect sees it; read after every call into the dialect.
    std::function<contracts::SessionState()> state;
    std::function<Result<std::vector<contracts::HarnessModel>>(Engine&)> models;
    std::function<Result<contracts::SubagentTranscript>(Engine&, const std::string& id)> subagent;
    // Sent before the process is stopped (`exit`, `abort`).
    std::function<void(Engine&)> stop;
    Framing framing;
    contracts::Caps caps;
};

// One harness: the catalog row.
struct Harness {
    contracts::HarnessMeta meta;
    std::function<Dialect()> dialect;
    // Account operations for an optional executable override.
    std::function<contracts::AccountOps(std::optional<std::filesystem::path> exe)> account;
    std::optional<contracts::NativeOps> native;
};

// Every harness in display order: omp, claude-code, codex, opencode, acp, omp2.
[[nodiscard]] std::span<const Harness> catalog();
[[nodiscard]] const Harness* find(std::string_view id);
// The account rows of every harness that has one (for `models::Service`).
[[nodiscard]] std::vector<contracts::HarnessAccount> accounts();

// Opens a web URL with the platform opener; refuses anything but http(s).
[[nodiscard]] Result<> open_url(std::string_view url);

// Native sessions of every harness under `home`, newest first.
[[nodiscard]] std::vector<contracts::NativeSession> discover_native(const std::filesystem::path& home);
// The harness a session file belongs to, from where it is and how it starts.
[[nodiscard]] std::optional<std::string_view> native_harness_of(const std::filesystem::path& path);

// omp sessions of one project folder: `<agent_dir>/sessions/<project>/*.jsonl` whose header `cwd`
// is `folder`, newest first, one per native id.
struct ProjectSession {
    std::string id;
    std::filesystem::path path;
    std::string title;
    std::int64_t modified = 0; // unix ms
    friend bool operator==(const ProjectSession&, const ProjectSession&) = default;
};
[[nodiscard]] Result<std::vector<ProjectSession>> project_history(const std::filesystem::path& agent_dir,
                                                                  const std::filesystem::path& folder);
[[nodiscard]] Result<std::optional<ProjectSession>> project_session(const std::filesystem::path& path,
                                                                    const std::filesystem::path& folder);
// Deletes session `id` of `folder` with its sidecar directory; `not_found` when unlisted.
[[nodiscard]] Result<> delete_project_session(const std::filesystem::path& agent_dir, const std::filesystem::path& folder,
                                              std::string_view id);

// Checks candidate omp `config.yml` (each `expected` key must read back) or `models.yml` text with
// the omp CLI in an isolated agent dir; `rejected` with omp's complaint otherwise.
[[nodiscard]] Result<> validate_omp_config(const std::filesystem::path& omp, std::string_view text,
                                           const std::vector<std::pair<std::string, Json>>& expected);
[[nodiscard]] Result<> validate_omp_models(const std::filesystem::path& omp, std::string_view text);

// Turns `input` into a short text following `instructions` with one omp oneshot run (titles,
// compaction summaries, advisor reviews, changelogs).
[[nodiscard]] Result<std::string> summarize(std::string_view instructions, std::string_view input,
                                            std::optional<std::string> model = {});

class Transport;

// A running session of any harness. Commands block until the harness accepted them; the
// harness's activity is written to the session's sink as it arrives.
class Engine {
  public:
    // Launches `harness` and opens the session. `dom` is the session so far (resume, fork) and
    // empty for a start; `sink` receives every patch and must outlive the engine.
    [[nodiscard]] static Result<std::unique_ptr<Engine>> start(const Harness& harness, contracts::SessionConfig config,
                                                               contracts::Mode mode, core::PatchSink& sink,
                                                               const core::Dom& dom = {});
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // `busy` while a turn runs (unless the harness queues), `closed` once gone, `unsupported`
    // for commands the harness lacks.
    Result<> send(contracts::Command command);
    Result<> interrupt() { return send(contracts::Interrupt{}); }
    Result<> answer(contracts::Answer answer) { return send(std::move(answer)); }
    [[nodiscard]] Result<std::vector<contracts::HarnessModel>> models();
    [[nodiscard]] Result<contracts::SubagentTranscript> subagent(const std::string& id);
    [[nodiscard]] contracts::SessionState state() const;
    // Waits until no turn runs; `closed` when the harness went away, `timeout` on timeout.
    Result<> wait_idle(std::optional<ms> timeout = {});
    // Stops the harness; the session can be resumed later.
    void shutdown();
    [[nodiscard]] const contracts::Caps& caps() const noexcept { return dialect_.caps; }
    [[nodiscard]] std::string_view harness() const noexcept { return harness_; }

    // ---- for dialects ----
    [[nodiscard]] core::DomWriter writer() const { return core::DomWriter(sink_); }
    [[nodiscard]] core::PatchSink& sink() const { return sink_; }
    [[nodiscard]] const contracts::SessionConfig& config() const noexcept { return config_; }
    // A request; waits for its response (frames that arrive meanwhile are decoded after).
    Result<Json> request(std::string_view method, Json params, ms timeout = ms(120'000));
    Result<> notify(std::string_view method, Json params);
    // The id the next `request` will use.
    [[nodiscard]] std::string next_request_id() const;
    // Answers a JSON-RPC server request.
    Result<> respond(const Json& id, Result<Json> result);
    Result<> write(const Json& frame);
    // http_sse: one request against `base_url` (`body` null: GET).
    Result<Json> http(std::string_view method, std::string_view path, const Json* body = nullptr);
    // http_sse: decodes the server-sent events of `path` until shutdown.
    void listen(std::string path);
    // Runs `job` on its own thread (host tool calls), joined at shutdown.
    void spawn(std::function<void()> job);
    // Runs `f(dialect state)` serialized with every other dialect call, from a spawned job.
    void locked(const std::function<void()>& f);

  private:
    Engine(const Harness& harness, contracts::SessionConfig config, core::PatchSink& sink);
    void inbound(std::optional<Json> frame, const Error* closed);
    void sync_state();
    void run_decoder();

    std::string harness_;
    contracts::SessionConfig config_;
    core::PatchSink& sink_;
    Dialect dialect_;
    std::unique_ptr<Transport> transport_;
    std::recursive_mutex dialect_mutex_;
    mutable std::mutex state_mutex_;
    std::condition_variable state_cv_;
    contracts::SessionState state_ = contracts::SessionState::Idle;
    std::deque<std::pair<std::optional<Json>, std::optional<Error>>> queue_;
    std::condition_variable queue_cv_;
    bool stopping_ = false, gone_ = false;
    std::vector<std::jthread> jobs_;
    std::jthread decoder_;
};

// The one session type the app holds.
using HarnessSession = Engine;

} // namespace loa::harness
