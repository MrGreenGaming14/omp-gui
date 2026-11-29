#pragma once

// Projects: the sessions of a project, its settings and ideas notes (one JSON + one Markdown
// file per project), `.omgui` folder links, session include/exclude, digests rebuilt on one
// debounced worker thread, ranked context for new chats and the `project_search` /
// `project_read` tools. Calls block.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "loa/bus/bus.hpp"
#include "loa/bus/journal.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/core/dom.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/settings/settings.hpp"

namespace loa::projects {

using Path = std::filesystem::path;
using DomPtr = std::shared_ptr<const core::Dom>;

// A file every chat of the project should know about, with why it is pinned.
struct PinnedFile {
    std::string path;
    std::optional<std::string> note;
    friend bool operator==(const PinnedFile&, const PinnedFile&) = default;
};
LOA_FIELDS(PinnedFile) {
    f("path", s.path, settings::Required);
    f("note", s.note);
}
// `<dir>/<project>.json`. `digest_model` none uses the summarizer's default; `folder` is the
// project's working directory; `ideas_in_context` shares the ideas notes with new chats.
struct ProjectSettings {
    std::string instructions;
    std::vector<PinnedFile> pinned;
    std::optional<std::string> digest_model;
    std::optional<Path> folder;
    bool ideas_in_context = false;
    friend bool operator==(const ProjectSettings&, const ProjectSettings&) = default;
};
LOA_FIELDS(ProjectSettings) {
    f("instructions", s.instructions);
    f("pinned", s.pinned);
    f("digest_model", s.digest_model);
    f("folder", s.folder);
    f("ideas_in_context", s.ideas_in_context, settings::OmitDefault);
}

// A touched file and a one line note (`"path: note"` in the DOM).
struct FileNote {
    std::string path, note;
    friend bool operator==(const FileNote&, const FileNote&) = default;
};
// What a digest says about its session; `pointers` are the turns it came from.
struct DigestContent {
    std::string summary;
    std::vector<std::string> decisions;
    std::vector<FileNote> files;
    std::vector<std::string> open_items;
    std::vector<core::NodeId> pointers;
    friend bool operator==(const DigestContent&, const DigestContent&) = default;
};
// The `<digest>` under a session's root; stale when the session moved past `source_seq` plus
// the digest's own write, or after a failed rebuild.
struct Digest {
    core::NodeId node;
    DigestContent content;
    std::uint64_t source_seq = 0;
    bool stale = false;
    std::optional<std::string> model;
    friend bool operator==(const Digest&, const Digest&) = default;
};
enum class DigestState : std::uint8_t { Missing, Fresh, Stale };
[[nodiscard]] std::optional<Digest> digest_of(const core::Dom& dom);

// One session on the project screen.
struct SessionRow {
    std::string id;
    std::optional<std::string> title, harness;
    std::int64_t created = 0, last_active = 0;
    std::size_t turns = 0;
    bool excluded = false;
    DigestState digest_state = DigestState::Missing;
    std::optional<DigestContent> digest;
    std::optional<std::string> digest_model;
    friend bool operator==(const SessionRow&, const SessionRow&) = default;
};
// The ideas notes as read, with the file as seen so a save refuses outside edits.
struct Ideas {
    std::string text;
    runtime::fs::Snapshot file;
};
struct ProjectOverview {
    std::string name;
    std::optional<std::string> cwd;
    ProjectSettings settings;
    Result<Ideas> ideas;
    std::vector<SessionRow> sessions; // newest activity first
};
// `cwd` is the folder when set, else the latest session's; `last_active` in Unix ms.
struct ProjectSummary {
    std::string name;
    std::optional<std::string> cwd;
    std::size_t sessions = 0;
    std::int64_t last_active = 0;
    friend bool operator==(const ProjectSummary&, const ProjectSummary&) = default;
};

// ---- search and read ----

enum class TextMode : std::uint8_t { Phrase, AllWords };
// Case insensitive. Without `kind` a node matches on its own text and attributes; with it, a
// node of that kind matches when the text appears anywhere inside. `attrs`: name and an
// optional part of its value.
struct SearchQuery {
    std::optional<std::string> text;
    TextMode mode = TextMode::Phrase;
    std::optional<core::ElementKind> kind;
    std::vector<std::pair<std::string, std::optional<std::string>>> attrs;
    std::optional<std::vector<std::string>> sessions;
    std::optional<std::string> skip_session; // the calling chat
    bool include_excluded = false;
    std::size_t limit = 0;
    std::optional<std::string> cursor;
};
struct SearchHit {
    std::string session;
    std::optional<std::string> session_title;
    core::NodeId node;
    core::ElementKind kind;
    std::string snippet;
    std::string path; // ancestor labels joined by ` > `
};
struct SearchPage {
    std::vector<SearchHit> hits;
    std::size_t total = 0;
    std::optional<std::string> next_cursor;
};
struct ReadPage {
    std::string session;
    core::NodeId node;
    std::string text;
    std::size_t offset = 0;
    std::optional<std::size_t> next_offset;
    std::size_t total_bytes = 0;
};

inline constexpr std::string_view PROJECT_SEARCH = "project_search";
inline constexpr std::string_view PROJECT_READ = "project_read";
inline constexpr std::string_view LINKS_DIR = ".omgui";

// ---- the service ----

// One summarizer call: the digest model (none: default), instructions and transcript ->
// the answer and the model name to record.
using Summarize = std::function<Result<std::pair<std::string, std::optional<std::string>>>(std::optional<std::string> model,
                                                                                         const std::string& instructions,
                                                                                         const std::string& transcript)>;

// What a rebuild did; `error` empty on success, `skipped` for sessions that need none.
struct RebuildOutcome {
    std::string session;
    std::uint64_t source_seq = 0;
    bool skipped = false;
    std::string error;
    friend bool operator==(const RebuildOutcome&, const RebuildOutcome&) = default;
};

struct ServiceConfig {
    std::chrono::milliseconds debounce = std::chrono::seconds(10); // quiet time after a turn end
    std::size_t context_budget = 4'000;                            // tokens
    std::size_t max_prompt_chars = 24'000, full_turns = 4, message_chars = 2'000, tool_chars = 400, brief_chars = 200;
};

class Service {
  public:
    // `journals` is the session library's root (`<journals>/<session id>`); `settings_dir` holds
    // the project files. Outcomes go to `on_rebuilt` on the worker thread.
    Service(std::shared_ptr<bus::Bus> bus, Path journals, Path settings_dir, Summarize summarize, ServiceConfig config = {},
            std::function<void(const RebuildOutcome&)> on_rebuilt = {});
    ~Service();
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    // Queues a digest rebuild once `session` goes quiet (after a turn end or compaction).
    void notify(std::string_view session) const;
    // Most recently active first; also syncs each stored folder's `.omgui` links.
    [[nodiscard]] Result<std::vector<ProjectSummary>> projects() const;
    // Returns the folder stored (a new directory when the folder is the system temp dir).
    [[nodiscard]] Result<std::optional<Path>> create(std::string_view name, const ProjectSettings& settings) const;
    [[nodiscard]] Result<Path> set_folder(std::string_view project, Path folder) const;
    // Leaves its sessions in no project; returns how many it had.
    [[nodiscard]] Result<std::size_t> remove(std::string_view project) const;
    // Out of every project when none or blank.
    [[nodiscard]] Result<> move_session(std::string_view session, std::optional<std::string_view> project) const;
    [[nodiscard]] Result<ProjectSettings> settings(std::string_view project) const;
    [[nodiscard]] Result<ProjectOverview> overview(std::string_view project) const;
    // Stores the settings, then the ideas notes when given (`conflict` when the file changed).
    [[nodiscard]] Result<std::optional<runtime::fs::Snapshot>> save_settings(std::string_view project, const ProjectSettings& settings,
                                                                             std::optional<std::pair<runtime::fs::Snapshot, std::string>> ideas) const;
    // Including again queues a rebuild; whether anything changed.
    [[nodiscard]] Result<bool> set_excluded(std::string_view session, bool excluded) const;
    // Markdown context for a new chat; none when empty.
    [[nodiscard]] Result<std::optional<std::string>> context(std::string_view project, std::optional<std::string_view> session,
                                                             std::string_view query) const;
    [[nodiscard]] Result<SearchPage> search(std::string_view project, const SearchQuery& query) const;
    // The subtree under `node` (none: the session), as `kind #id attr=value` lines, paged.
    [[nodiscard]] Result<ReadPage> read(std::string_view project, std::string_view session, std::optional<core::NodeId> node,
                                        std::size_t offset, std::size_t max_bytes) const;
    // `project_search` and `project_read`, for the calling session's project.
    [[nodiscard]] std::vector<contracts::ToolSpec> tools() const;
    // Native ids already in Loa for `harness`, mapped to their session ids.
    [[nodiscard]] Result<std::map<std::string, std::string>> native_sessions(std::string_view harness) const;

    struct Inner;

  private:
    std::shared_ptr<Inner> inner_;
};

} // namespace loa::projects
