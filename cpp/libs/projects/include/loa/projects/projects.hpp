#pragma once

// Projects: a project's sessions, their digests, ranked project context for new chats, and the
// `project_search` / `project_read` tools. Every path that shows sessions starts at `visible_sessions`, so a
// denied session never leaks.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/patch.hpp"
#include "loa/core/schema.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/text.hpp"
#include "loa/settings/projects.hpp"

namespace loa::projects {

enum class ErrorKind : std::uint8_t {
    // A port (session source, settings store, writer) failed.
    Port,
    // Missing, in another project or denied: not told apart, so access isn't revealed.
    SessionNotFound,
    NodeNotFound,
    Summarizer,
    InvalidAnswer,
    NothingToDigest,
    Arguments,
    EmptyName,
    ProjectExists,
    // A file the user also edits outside Loa changed after it was loaded; nothing was written.
    ChangedOnDisk,
    Commit,
    Io,
};

struct Error {
    ErrorKind kind = ErrorKind::Port;
    // The message, session id or project name.
    std::string detail;
    std::uint64_t node = 0;      // NodeNotFound
    std::filesystem::path path;  // ChangedOnDisk

    [[nodiscard]] static Error port(std::string message) { return {ErrorKind::Port, std::move(message)}; }
    [[nodiscard]] static Error session_not_found(std::string session) { return {ErrorKind::SessionNotFound, std::move(session)}; }
    [[nodiscard]] static Error node_not_found(std::string session, std::uint64_t node) {
        return {ErrorKind::NodeNotFound, std::move(session), node};
    }
    [[nodiscard]] static Error summarizer(std::string message) { return {ErrorKind::Summarizer, std::move(message)}; }
    [[nodiscard]] static Error invalid_answer(std::string why) { return {ErrorKind::InvalidAnswer, std::move(why)}; }
    [[nodiscard]] static Error nothing_to_digest() { return {ErrorKind::NothingToDigest, {}}; }
    [[nodiscard]] static Error arguments(std::string why) { return {ErrorKind::Arguments, std::move(why)}; }
    [[nodiscard]] static Error empty_name() { return {ErrorKind::EmptyName, {}}; }
    [[nodiscard]] static Error project_exists(std::string name) { return {ErrorKind::ProjectExists, std::move(name)}; }
    [[nodiscard]] static Error changed_on_disk(std::filesystem::path path) { return {ErrorKind::ChangedOnDisk, {}, 0, std::move(path)}; }
    [[nodiscard]] static Error commit(std::string message) { return {ErrorKind::Commit, std::move(message)}; }
    [[nodiscard]] static Error io(std::string message) { return {ErrorKind::Io, std::move(message)}; }

    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] loa::Error to_error() const;
    friend bool operator==(const Error&, const Error&) = default;
};

template <class T = void>
using Result = std::expected<T, Error>;

// Unicode-aware string helpers with Rust `str` semantics.
namespace text {
[[nodiscard]] bool is_whitespace(char32_t c) noexcept;
[[nodiscard]] bool is_alphanumeric(char32_t c) noexcept;
[[nodiscard]] std::string to_lowercase(std::string_view s);
// Split on `\n`, a trailing `\r` dropped, no empty last line.
[[nodiscard]] std::vector<std::string_view> lines(std::string_view s);
[[nodiscard]] std::vector<std::string_view> split_whitespace(std::string_view s);
[[nodiscard]] std::string_view trim(std::string_view s);
// The words of `s` joined by single spaces.
[[nodiscard]] std::string one_line(std::string_view s);
// `format!("{s:?}")`.
[[nodiscard]] std::string debug_str(std::string_view s);
// An optional `+`, then at least one ASCII digit, no overflow.
[[nodiscard]] std::optional<std::size_t> parse_usize(std::string_view s);
// Decodes the char at `i` (a bad byte decodes as itself) and advances `i`.
[[nodiscard]] char32_t decode(std::string_view s, std::size_t& i) noexcept;
void encode(char32_t c, std::string& out);
} // namespace text

// What a project listing knows about a session.
struct SessionInfo {
    std::string id;
    std::string project;
    // Owner node key.
    std::string node;
    std::int64_t created = 0;
    // The `<session title>`, else the first line of the first user prompt.
    std::optional<std::string> title;

    // None without a `<session id>` or a project.
    [[nodiscard]] static std::optional<SessionInfo> from_dom(const core::Dom& dom);
    friend bool operator==(const SessionInfo&, const SessionInfo&) = default;
};

// The session's `<session project>`, trimmed; none when blank.
[[nodiscard]] std::optional<std::string> session_project(const core::Dom& dom);

// Loads the sessions of a project. Implementations block (journal reads).
class SessionSource {
  public:
    virtual ~SessionSource() = default;
    // Every session of `project`, in any order.
    [[nodiscard]] virtual Result<std::vector<SessionInfo>> list(std::string_view project) const = 0;
    [[nodiscard]] virtual Result<std::shared_ptr<const core::Dom>> load(std::string_view session) const = 0;
};

// Commits drafts to a session.
class SessionWriter {
  public:
    virtual ~SessionWriter() = default;
    [[nodiscard]] virtual Result<core::Patch> commit(std::string_view session, core::Draft draft) const = 0;
};

// Which sessions this node's user may see through projects.
class Access {
  public:
    virtual ~Access() = default;
    [[nodiscard]] virtual bool can_open(const SessionInfo& session) const = 0;
};

class LocalOnly final : public Access {
  public:
    [[nodiscard]] bool can_open(const SessionInfo&) const override { return true; }
};

// The visible sessions of `project`, newest first (ties by id).
[[nodiscard]] Result<std::vector<SessionInfo>> visible_sessions(const SessionSource& source, const Access& access,
                                                                std::string_view project);
// SessionNotFound when missing, elsewhere or denied.
[[nodiscard]] Result<std::shared_ptr<const core::Dom>> open_visible(const SessionSource& source, const Access& access,
                                                                    std::string_view project, std::string_view id);

// One JSON file per project in `dir`, written atomically, named by the project percent encoded; its ideas
// notes are the Markdown file of the same name ending in `.ideas.md`. A project without any gets defaults and
// empty notes.
class FileSettingsStore {
  public:
    explicit FileSettingsStore(std::filesystem::path dir) : dir_(std::move(dir)) {}

    [[nodiscard]] const std::filesystem::path& dir() const noexcept { return dir_; }
    [[nodiscard]] std::filesystem::path path(std::string_view project) const;
    [[nodiscard]] std::filesystem::path ideas_path(std::string_view project) const;

    [[nodiscard]] Result<settings::ProjectSettings> load(std::string_view project) const;
    [[nodiscard]] Result<> save(std::string_view project, const settings::ProjectSettings& settings) const;
    // The projects that have settings, sorted by name.
    [[nodiscard]] Result<std::vector<std::string>> names() const;
    // Forgets the settings and ideas notes; nothing happens when it has none.
    [[nodiscard]] Result<> remove(std::string_view project) const;
    // The notes as the user wrote them, empty when none, with the file as seen.
    [[nodiscard]] Result<settings::Ideas> load_ideas(std::string_view project) const;
    // Replaces the notes byte for byte, unless the file changed since `seen` was loaded: then ChangedOnDisk
    // and nothing is written. Returns the file as written.
    [[nodiscard]] Result<runtime::fs::Snapshot> save_ideas(std::string_view project, runtime::fs::Snapshot seen,
                                                          std::string_view text) const;

  private:
    std::filesystem::path dir_;
};

// The file stem for `project`: every byte except ASCII alphanumerics, `-` and `_` as `%XX` (uppercase hex).
[[nodiscard]] std::string encode_name(std::string_view project);
// None for a malformed escape or bytes that aren't UTF-8.
[[nodiscard]] std::optional<std::string> decode_name(std::string_view stem);

// serde_json of `ProjectSettings` (`skip_serializing_if` fields left out).
[[nodiscard]] runtime::json::Value settings_to_json(const settings::ProjectSettings& settings);
[[nodiscard]] std::expected<settings::ProjectSettings, std::string> settings_from_json(const runtime::json::Value& json);

[[nodiscard]] bool is_excluded(const core::Dom& dom);
// None when the toggle already has that value.
[[nodiscard]] std::optional<core::Draft> exclude_draft(const core::Dom& dom, bool excluded);

// A project's `.omgui` folder: one symlink per directory its sessions run in. A `.gitignore` of `*` keeps the
// links out of git.
namespace links {
inline constexpr std::string_view LINKS_DIR = ".omgui";
inline constexpr std::string_view GITIGNORE = ".gitignore";

// Makes `<folder>/.omgui` hold exactly one link to each of `dirs` that exists, except `folder`. A link is
// named after its directory, with `-2`, `-3`, … on a clash. Links to other directories are removed; anything
// else is left alone. With no links left the folder is removed.
[[nodiscard]] std::expected<void, loa::Error> sync(const std::filesystem::path& folder,
                                                   const std::set<std::filesystem::path>& dirs);
// Removes the links and `.gitignore`, then the folder when nothing else is in it.
[[nodiscard]] std::expected<void, loa::Error> remove(const std::filesystem::path& folder);
} // namespace links

// Extension attribute: patches the digest's own write committed (old removed, new inserted).
inline constexpr std::string_view OWN_PATCHES = "x-own_patches";

// The `<digest>` under a session's `<session>`. It is stale when the session has patches beyond `source_seq`
// and its own write, or `stale` is set.
struct Digest {
    core::NodeId node;
    settings::DigestContent content;
    std::uint64_t source_seq = 0;
    bool stale = false;
    std::optional<std::string> model;
    friend bool operator==(const Digest&, const Digest&) = default;
};

[[nodiscard]] std::optional<Digest> digest_of(const core::Dom& dom);
[[nodiscard]] settings::DigestState digest_state(const core::Dom& dom);
// The drafts that replace the digest; commit them in order, back to back. Empty without a `<session>` root.
[[nodiscard]] std::vector<core::Draft> write_drafts(const core::Dom& dom, const settings::DigestContent& content,
                                                    std::uint64_t source_seq, std::optional<std::string_view> model,
                                                    std::int64_t created);
// Flags the digest stale (after a failed rebuild), unless it already is.
[[nodiscard]] std::optional<core::Draft> mark_stale_draft(const core::Dom& dom);

using contracts::Summarizer;

// Picks the `Summarizer` for a model or role (none: the default) and the model name recorded as
// `<digest model>`.
class Summarizers {
  public:
    virtual ~Summarizers() = default;
    [[nodiscard]] virtual std::pair<std::shared_ptr<const Summarizer>, std::optional<std::string>> on(
        std::optional<std::string_view> model) const = 0;
};

// Size bounds of the digest prompt, in bytes.
struct PromptLimits {
    // Whole transcript; older turns are dropped past it.
    std::size_t max_chars = 24'000;
    // Newest turns rendered whole.
    std::size_t full_turns = 4;
    std::size_t message_chars = 2'000;
    // A tool input or result in a whole turn.
    std::size_t tool_chars = 400;
    // A message in an abbreviated turn.
    std::size_t brief_chars = 200;
    friend bool operator==(const PromptLimits&, const PromptLimits&) = default;
};

// A rendered transcript and its `T<n>` turn labels.
struct DigestPrompt {
    std::string text;
    std::vector<core::NodeId> labels;
    std::uint64_t source_seq = 0;
};

struct BuiltDigest {
    settings::DigestContent content;
    std::uint64_t source_seq = 0;
    std::optional<std::string> model;
};

// Turns session DOMs into digests with one summarizer call each: recent turns whole, older ones abbreviated,
// tool output clipped.
class Digester {
  public:
    Digester(std::shared_ptr<const Summarizers> summarizers, PromptLimits limits)
        : summarizers_(std::move(summarizers)), limits_(limits) {}

    // `model` is the project's digest model. `dom` must outlive the coroutine.
    [[nodiscard]] contracts::Awaitable<Result<BuiltDigest>> digest(const core::Dom& dom, std::optional<std::string> model) const;

  private:
    std::shared_ptr<const Summarizers> summarizers_;
    PromptLimits limits_;
};

// NothingToDigest without turns.
[[nodiscard]] Result<DigestPrompt> build_prompt(const core::Dom& dom, const PromptLimits& limits);
// Parses and validates an answer to `prompt`, ignoring text around the JSON object.
[[nodiscard]] Result<settings::DigestContent> parse_answer(std::string_view text, const DigestPrompt& prompt);

// One session's digest offered for project context.
struct Candidate {
    std::string session;
    std::optional<std::string> title;
    Digest digest;
    std::int64_t last_active = 0;
    bool excluded = false;

    // None without a digest.
    [[nodiscard]] static std::optional<Candidate> from_dom(const core::Dom& dom);
    friend bool operator==(const Candidate&, const Candidate&) = default;
};

// Unix ms of the latest turn start or end, else the session's creation.
[[nodiscard]] std::int64_t last_active(const core::Dom& dom);

// `relevance_weight` is BM25 relevance's share (0 to 1); recency, halving every `half_life_ms`, gets the rest.
struct RankParams {
    std::int64_t now = 0;
    std::int64_t half_life_ms = 7LL * 24 * 3600 * 1000;
    double relevance_weight = 0.7;
    std::size_t budget_tokens = 0;

    [[nodiscard]] static RankParams make(std::int64_t now, std::size_t budget_tokens) { return {now, 7LL * 24 * 3600 * 1000, 0.7, budget_tokens}; }
    friend bool operator==(const RankParams&, const RankParams&) = default;
};

struct Ranked {
    Candidate candidate;
    double score = 0;
    std::string section;
    friend bool operator==(const Ranked&, const Ranked&) = default;
};

// Ranks `candidates` against `query` and keeps, best first, those that fit the budget (a token is four bytes
// of the rendered section). Ties go to the most recently active, then the lower session id. Excluded sessions
// are dropped first, so they don't shift other scores.
[[nodiscard]] std::vector<Ranked> rank_and_pack(std::vector<Candidate> candidates, std::string_view query,
                                                const RankParams& params);

struct ContextRequest {
    std::string_view project;
    // The chat itself, left out of its own context.
    std::optional<std::string_view> session;
    // The chat's first prompt or title.
    std::string_view query;
    // Estimated tokens. Instructions, shared ideas notes and pins always go in; digests get what is left.
    std::size_t budget_tokens = 0;
    std::int64_t now = 0;
};

struct PackedContext {
    std::string project;
    settings::ProjectSettings settings;
    // When the project shares them with chats and they aren't blank.
    std::optional<std::string> ideas;
    std::vector<Ranked> digests;
};

// Shared ideas notes that can't be read are left out; the rest of the context still goes in.
[[nodiscard]] Result<PackedContext> build_context(const SessionSource& source, const Access& access,
                                                  const FileSettingsStore& store, const ContextRequest& request);
[[nodiscard]] std::string render_markdown(const PackedContext& context);

// `project_read` page sizes in bytes.
namespace read_pages {
inline constexpr runtime::text::Paginator PAGES{8'000, 32'000};
}

struct ReadRequest {
    std::string session;
    // None reads the whole session.
    std::optional<core::NodeId> node;
    std::size_t offset = 0;
    std::size_t max_bytes = 0;
};

struct ReadPage {
    std::string session;
    core::NodeId node;
    std::string text;
    std::size_t offset = 0;
    std::optional<std::size_t> next_offset;
    std::size_t total_bytes = 0;
};

[[nodiscard]] Result<ReadPage> read_subtree(const SessionSource& source, const Access& access, std::string_view project,
                                            const ReadRequest& request);
// `kind #id attr=value …` lines, each node's text one level deeper.
[[nodiscard]] std::string render_subtree(const core::Dom& dom, core::NodeId node);

// `project_search` hits per page.
namespace search_pages {
inline constexpr runtime::text::Paginator PAGES{20, 100};
}

enum class TextMode : std::uint8_t {
    // The whole query as one substring.
    Phrase,
    // Every whitespace separated word, anywhere.
    AllWords,
};

// An attribute the element must have; `value` matches part of it (any list item).
struct AttrFilter {
    std::string name;
    std::optional<std::string> value;
};

// Case insensitive. Without `kind` a node matches on its own text and string attributes; with it, a node of
// that kind matches when the text appears anywhere in its subtree. Excluded sessions only when asked.
struct SearchQuery {
    std::optional<std::string> text;
    TextMode mode = TextMode::Phrase;
    std::optional<core::ElementKind> kind;
    std::vector<AttrFilter> attrs;
    std::optional<std::vector<std::string>> sessions;
    // The calling chat, which already has its own record.
    std::optional<std::string> skip_session;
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
    // Ancestor labels from the `<session>` down to the hit's parent, joined by ` > `.
    std::string path;
};

struct SearchPage {
    std::vector<SearchHit> hits;
    // Hits across every visible session.
    std::size_t total = 0;
    std::optional<std::string> next_cursor;
};

[[nodiscard]] Result<SearchPage> search(const SessionSource& source, const Access& access, std::string_view project,
                                        const SearchQuery& query);

inline constexpr std::string_view PROJECT_SEARCH = "project_search";
inline constexpr std::string_view PROJECT_READ = "project_read";

// Both tools over `source`, for the calling session's project, showing what `access` allows.
[[nodiscard]] std::shared_ptr<contracts::ToolSet> tool_set(std::shared_ptr<const SessionSource> source,
                                                           std::shared_ptr<const Access> access);

} // namespace loa::projects
