#pragma once

// Internal: the service state and helpers shared by the projects sources.

#include <condition_variable>
#include <mutex>
#include <thread>

#include "loa/projects/projects.hpp"

namespace loa::projects {

namespace text {
std::string lower(std::string_view s);              // Unicode lowercase
bool alnum(char32_t c);                             // Unicode letter or digit
char32_t decode(std::string_view s, std::size_t& i); // a bad byte decodes as itself
std::string_view trim(std::string_view s);
std::string one_line(std::string_view s); // words joined by single spaces
} // namespace text

// The session root's `<session project>`, trimmed; none when blank.
std::optional<std::string> project_of(const core::Dom& dom);
bool is_excluded(const core::Dom& dom);
DigestState digest_state(const core::Dom& dom);
// Unix ms of the latest turn start or end, else the session's creation.
std::int64_t last_active(const core::Dom& dom);

struct SessionInfo {
    std::string id, project;
    std::int64_t created = 0;
    std::optional<std::string> title;
};

struct Service::Inner {
    std::shared_ptr<bus::Bus> bus;
    bus::Store store;
    Path dir;
    Summarize summarize;
    ServiceConfig config;
    std::function<void(const RebuildOutcome&)> on_rebuilt;

    mutable std::mutex mutex; // guards cache, due, stopping
    mutable std::map<std::string, std::pair<std::uint64_t, DomPtr>, std::less<>> cache;
    std::map<std::string, std::chrono::steady_clock::time_point> due;
    bool stopping = false;
    std::condition_variable wake;
    std::jthread worker;

    // ---- sessions ----
    Result<DomPtr> load(std::string_view session) const; // null when missing
    Result<std::vector<std::pair<SessionInfo, DomPtr>>> all() const;
    Result<> commit(std::string_view session, core::Draft draft) const;
    // The project's visible sessions, newest first.
    Result<std::vector<std::pair<SessionInfo, DomPtr>>> sessions_of(std::string_view project) const;
    // ---- files ----
    Path settings_path(std::string_view project) const;
    Path ideas_path(std::string_view project) const;
    Result<ProjectSettings> load_settings(std::string_view project) const;
    Result<Ideas> load_ideas(std::string_view project) const;
    Result<std::vector<std::string>> names() const;
    // ---- digests ----
    void run(std::stop_token stop);
    RebuildOutcome rebuild(const std::string& session) const;
    Result<std::string> context(std::string_view project, std::optional<std::string_view> session, std::string_view query) const;
};

} // namespace loa::projects
