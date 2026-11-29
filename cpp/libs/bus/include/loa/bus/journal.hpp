#pragma once

// The on-disk journal of one session. A session directory holds:
// - `journal.loaj`: `LOAJRNL\0` + format version, a header record (session id, parent, fork
//   point), then one record per patch. A record is `[len u32 LE][crc32 u32 LE][protobuf]`.
// - `snapshot.loas`: the DOM at some seq plus the journal offset after it, written atomically.
// - `lock`: held while a `Journal` is open, so a session has one writer.
// A torn last record (crash mid-append) is cut on open; damage followed by data is `corrupt`.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/core/dom.hpp"
#include "loa/runtime/error.hpp"

namespace loa::bus {

inline constexpr std::string_view JOURNAL_FILE = "journal.loaj";

// When appends are fsynced: never (only on close/snapshot), in batches of 64 patches or 200 ms,
// or after every patch. Appends always reach the OS at once, so only power loss is at stake.
enum class Sync { none, batch, every_frame };

struct SessionMeta {
    std::string id;
    std::optional<std::string> parent; // session this one was forked from
    std::uint64_t forked_at = 0;       // parent patch the fork continues after
    std::uint64_t last_seq = 0;
    std::filesystem::path dir;
    std::string error; // `Journal::list` only: why the journal can't be read
    friend bool operator==(const SessionMeta&, const SessionMeta&) = default;
};

class Journal {
  public:
    // Creates `dir` with an empty journal; `already_exists` when one is there.
    [[nodiscard]] static Result<Journal> create(const std::filesystem::path& dir, const SessionMeta& meta,
                                                Sync sync = Sync::batch);
    // Opens for appending: takes the lock (`locked` when held) and cuts a torn tail.
    [[nodiscard]] static Result<Journal> open(const std::filesystem::path& dir, Sync sync = Sync::batch);
    // Reads without locking or repairing.
    [[nodiscard]] static Result<SessionMeta> inspect(const std::filesystem::path& dir);
    [[nodiscard]] static Result<core::Dom> read_dom(const std::filesystem::path& dir,
                                                    std::optional<std::uint64_t> at_seq = {});
    // Patches from `from_seq` (1 when 0) to the end, without locking.
    [[nodiscard]] static Result<std::vector<core::Patch>> read(const std::filesystem::path& dir, std::uint64_t from_seq = 1);
    // Every session directory under `root`, sorted by id; unreadable ones carry `error`.
    [[nodiscard]] static Result<std::vector<SessionMeta>> list(const std::filesystem::path& root);
    // Deletes a session directory; `locked` while open.
    [[nodiscard]] static Result<> remove(const std::filesystem::path& dir);
    // Checks that `id` is safe as a directory name on every platform.
    [[nodiscard]] static Result<> validate_id(std::string_view id);

    Journal(Journal&&) noexcept;
    Journal& operator=(Journal&&) noexcept;
    ~Journal(); // syncs, unlocks

    [[nodiscard]] const SessionMeta& meta() const noexcept { return meta_; }
    [[nodiscard]] std::uint64_t last_seq() const noexcept { return meta_.last_seq; }
    [[nodiscard]] const std::filesystem::path& dir() const noexcept { return meta_.dir; }

    // Appends the patch after `last_seq`. With `applied` (the DOM after it), snapshots when due.
    [[nodiscard]] Result<> append(const core::Patch& patch, const core::Dom* applied = nullptr);
    [[nodiscard]] Result<> sync();
    [[nodiscard]] Result<> snapshot(const core::Dom& dom);
    // The DOM at the end, or at `at_seq`.
    [[nodiscard]] Result<core::Dom> load(std::optional<std::uint64_t> at_seq = {}) const;
    // Drops every patch after `seq` (rewind).
    [[nodiscard]] Result<> truncate(std::uint64_t seq);
    // Forks after patch `at_seq` into sibling directory `new_id`; the fork's first own patches
    // set the root's `id`, `parent_session` and `forked_at`.
    [[nodiscard]] Result<Journal> fork(std::uint64_t at_seq, std::string_view new_id) const;

    // Patches between snapshots.
    std::uint64_t snapshot_every = 1000;

  private:
    Journal() = default;
    [[nodiscard]] Result<> write_raw(std::string_view bytes);

    SessionMeta meta_;
    int fd_ = -1, lock_ = -1;
    Sync sync_ = Sync::batch;
    std::uint64_t data_start_ = 0, end_ = 0, snap_seq_ = 0, pending_ = 0;
    std::chrono::steady_clock::time_point oldest_{};
};

} // namespace loa::bus
