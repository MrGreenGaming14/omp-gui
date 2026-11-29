#pragma once

// The client methods ACP agents call: `fs/*` and `terminal/*`, confined to the session cwd.
// Terminals run under a pseudo-terminal (forkpty on POSIX, ConPTY in a job object on Windows).

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "loa/runtime/error.hpp"

#include "../kit.hpp"

namespace loa::harness::acp {

// A JSON-RPC error answer: code and message.
struct HostError {
    std::int64_t code;
    std::string message;
};
template <typename T = Json>
using HostResult = std::expected<T, HostError>;

// The last `limit` bytes of a command's output, cut at a UTF-8 boundary.
class TailBuffer {
  public:
    explicit TailBuffer(std::optional<std::size_t> limit = std::nullopt) : limit_(limit) {}
    void push(std::string_view chunk);
    [[nodiscard]] std::string text() const { return kit::utf8_lossy(bytes_); }
    [[nodiscard]] bool truncated() const noexcept { return truncated_; }

  private:
    std::string bytes_;
    std::optional<std::size_t> limit_;
    bool truncated_ = false;
};

class Host {
  public:
    struct Terminal;

    // A host for `cwd`; fails when it can't be canonicalized.
    [[nodiscard]] static std::expected<std::shared_ptr<Host>, loa::Error> create(const std::filesystem::path& cwd);
    ~Host() { release_all(); }
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
    // `path` (absolute, or relative to the root) inside the root; `..`, and symlinks that lead
    // out, are refused (`ErrorCode::permission_denied`).
    [[nodiscard]] std::expected<std::filesystem::path, loa::Error> resolve(std::string_view path) const;
    [[nodiscard]] HostResult<> serve(const std::string& method, const Json& request) const;
    // Kills every command; the session is gone.
    void release_all() const;

  private:
    explicit Host(std::filesystem::path root) : root_(std::move(root)) {}
    [[nodiscard]] HostResult<> create_terminal(const Json& request) const;
    [[nodiscard]] HostResult<std::shared_ptr<Terminal>> terminal(const Json& request, bool release = false) const;

    std::filesystem::path root_;
    mutable std::mutex mutex_;
    mutable std::map<std::string, std::shared_ptr<Terminal>> terminals_;
    mutable std::atomic<std::uint64_t> next_{1};
};

} // namespace loa::harness::acp
