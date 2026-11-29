#pragma once

// The projects service `loa-qt` holds: listing, creating, moving and deleting projects, the project screen,
// debounced digest rebuilds, chat context and tools.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/bus/bus.hpp"
#include "loa/bus/store.hpp"
#include "loa/projects/projects.hpp"

namespace asio {
class io_context;
}

namespace loa::projects {

enum class Decision : std::uint8_t {
    Rebuild,
    UpToDate,
    // No turns yet.
    Empty,
    // Excluded sessions get no digest.
    Excluded,
};

[[nodiscard]] Decision decide(const core::Dom& dom);

namespace rebuild_outcome {
struct Rebuilt {
    std::string session;
    std::uint64_t source_seq = 0;
    friend bool operator==(const Rebuilt&, const Rebuilt&) = default;
};
struct Skipped {
    std::string session;
    Decision decision = Decision::UpToDate;
    friend bool operator==(const Skipped&, const Skipped&) = default;
};
// The old digest, if any, is now flagged stale.
struct Failed {
    std::string session;
    std::string error;
    friend bool operator==(const Failed&, const Failed&) = default;
};
} // namespace rebuild_outcome

using RebuildOutcome = std::variant<rebuild_outcome::Rebuilt, rebuild_outcome::Skipped, rebuild_outcome::Failed>;

// A rebuild driver's outcomes, one per handled session; thread-safe.
class Outcomes {
  public:
    void push(RebuildOutcome outcome);
    // Marks the driver finished: `recv` returns none once drained.
    void finish();
    // Blocks until an outcome arrives, the driver finishes, or `timeout` passes.
    [[nodiscard]] std::optional<RebuildOutcome> recv(std::chrono::milliseconds timeout = std::chrono::hours(24));
    [[nodiscard]] std::optional<RebuildOutcome> try_recv();

  private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<RebuildOutcome> queue_;
    bool finished_ = false;
};

// Queues sessions for rebuild. Dropping the last copy closes the queue: pending sessions then run right away
// and the driver stops.
class RebuildSender {
  public:
    // False once the driver stopped.
    bool send(std::string session) const;

  private:
    friend struct RebuildDriver;
    struct Handle;
    explicit RebuildSender(std::shared_ptr<Handle> handle) : handle_(std::move(handle)) {}
    std::shared_ptr<Handle> handle_;
};

// Rebuilds missing or stale digests, debounced per session so a burst of turns costs one rebuild, one at a
// time. A failed rebuild keeps the old digest, flagged stale.
struct RebuildDriver {
    std::shared_ptr<const SessionSource> source;
    std::shared_ptr<const SessionWriter> writer;
    Digester digester;
    std::chrono::steady_clock::duration debounce;
    // Supplies each project's `digest_model`.
    std::shared_ptr<const FileSettingsStore> settings;

    // Runs on `context` until every sender is dropped and pending sessions are handled.
    [[nodiscard]] std::pair<RebuildSender, std::shared_ptr<Outcomes>> spawn(asio::io_context& context) &&;
};

// Every session of this node: live ones through their bus writer, the rest from their journal, opened only
// while read or written. Stored DOMs are cached by journal sequence. Cheap to copy; copies share the cache.
class LiveSessions final : public SessionSource, public SessionWriter {
  public:
    LiveSessions(std::shared_ptr<bus::Bus> bus, bus::Store store);

    // Every session that belongs to a project, live ones first, with its DOM. Unreadable ones are logged.
    [[nodiscard]] Result<std::vector<std::pair<SessionInfo, std::shared_ptr<const core::Dom>>>> all() const;
    // Native ids already in Loa for `harness`, mapped to their session ids.
    [[nodiscard]] Result<std::map<std::string, std::string>> native_sessions(std::string_view harness) const;

    [[nodiscard]] Result<std::vector<SessionInfo>> list(std::string_view project) const override;
    [[nodiscard]] Result<std::shared_ptr<const core::Dom>> load(std::string_view session) const override;
    [[nodiscard]] Result<core::Patch> commit(std::string_view session, core::Draft draft) const override;

  private:
    struct Inner;
    std::shared_ptr<Inner> inner_;
};

// `debounce`: quiet time after a turn end before a digest rebuild; `context_budget` in tokens.
struct ServiceConfig {
    std::chrono::steady_clock::duration debounce = std::chrono::seconds(10);
    std::size_t context_budget = 4'000;
    PromptLimits limits;
};

// `cwd` is its folder when set, else that of its latest session; `last_active` in Unix ms.
struct ProjectSummary {
    std::string name;
    std::optional<std::string> cwd;
    std::size_t sessions = 0;
    std::int64_t last_active = 0;
    friend bool operator==(const ProjectSummary&, const ProjectSummary&) = default;
};

// `folder`, unless it is the system temp folder itself: then a new directory inside it (`/tmp/.tmpAbC123`), so
// the project's files and links don't mix with everything else there.
[[nodiscard]] Result<std::filesystem::path> isolated(std::filesystem::path folder);

// Cheap to copy; every copy feeds the same rebuild driver.
class ProjectService {
  public:
    // Starts the rebuild driver on `context`; it stops with the last copy.
    [[nodiscard]] static std::pair<ProjectService, std::shared_ptr<Outcomes>> start(
        LiveSessions sessions, std::shared_ptr<const FileSettingsStore> settings, std::shared_ptr<const Access> access,
        std::shared_ptr<const Summarizers> summarizers, ServiceConfig config, asio::io_context& context);

    // Queues a digest rebuild once `session` goes quiet (after a turn end or compaction).
    bool notify(std::string_view session) const { return rebuild_.send(std::string(session)); }

    // Most recently active first; also syncs each stored folder's `.omgui` links.
    [[nodiscard]] Result<std::vector<ProjectSummary>> projects() const;
    // Returns the folder it stored, which `isolated` may have replaced.
    [[nodiscard]] Result<std::optional<std::filesystem::path>> create(std::string_view name,
                                                                      const settings::ProjectSettings& settings) const;
    // Makes `folder` (or an isolated one inside it) the project's folder and returns it.
    [[nodiscard]] Result<std::filesystem::path> set_folder(std::string_view project, std::filesystem::path folder) const;
    // Keeps its sessions in no project; returns how many it had.
    [[nodiscard]] Result<std::size_t> remove(std::string_view project) const;
    // Out of every project when none; a blank name counts as none.
    [[nodiscard]] Result<> move_session(std::string_view session, std::optional<std::string_view> project) const;
    [[nodiscard]] Result<settings::ProjectOverview> overview(std::string_view project) const;
    // Stores the settings, then the ideas notes when given. Returns the notes file as written.
    [[nodiscard]] Result<std::optional<runtime::fs::Snapshot>> save_settings(
        std::string_view project, const settings::ProjectSettings& settings,
        std::optional<std::pair<runtime::fs::Snapshot, std::string_view>> ideas) const;
    // Including again queues a rebuild; whether anything changed.
    [[nodiscard]] Result<bool> set_excluded(std::string_view session, bool excluded) const;
    // Markdown context for a new chat; none when empty.
    [[nodiscard]] Result<std::optional<std::string>> context(std::string_view project,
                                                             std::optional<std::string_view> session,
                                                             std::string_view query) const;
    // `project_search` and `project_read` for every new session.
    [[nodiscard]] std::pair<std::vector<contracts::HostToolSpec>, std::shared_ptr<const contracts::HostTools>> host_tools() const;

  private:
    ProjectService(LiveSessions sessions, std::shared_ptr<const FileSettingsStore> settings,
                   std::shared_ptr<const Access> access, RebuildSender rebuild, std::size_t context_budget)
        : sessions_(std::move(sessions)), settings_(std::move(settings)), access_(std::move(access)),
          rebuild_(std::move(rebuild)), context_budget_(context_budget) {}

    LiveSessions sessions_;
    std::shared_ptr<const FileSettingsStore> settings_;
    std::shared_ptr<const Access> access_;
    RebuildSender rebuild_;
    std::size_t context_budget_;
};

} // namespace loa::projects
