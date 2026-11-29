#pragma once

// The on-disk journal of one session. A session directory holds:
//
// - `journal.loaj`: `LOAJRNL\0` + format version, a framed header record
//   (`Header {session_id = 1; optional parent_session = 2; optional
//   forked_at = 3}`), then one framed record per patch (see `frame.hpp`)
// - `snap-<20-digit seq>.loas`: DOM snapshots, written atomically every N patches
// - `lock`: held while a `Journal` has the session open, so it has one writer

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/bus/error.hpp"
#include "loa/bus/frame.hpp"
#include "loa/core/dom.hpp"
#include "loa/runtime/fd.hpp"

namespace loa::bus {

inline constexpr std::string_view JOURNAL_FILE = "journal.loaj";
inline constexpr std::uint32_t FORMAT_VERSION = 1;

template <class T>
using JournalResult = std::expected<T, JournalError>;

namespace snapshot {

// Header of one snapshot file whose header checksum holds.
struct Meta {
    std::filesystem::path path;
    std::uint64_t seq = 0;
    std::uint64_t offset = 0;       // journal offset of the record after `seq`
    std::uint64_t prev_offset = 0;  // journal offset of the record at `seq`
    std::uint64_t body_len = 0;
    std::uint32_t body_crc = 0;
    friend bool operator==(const Meta&, const Meta&) = default;
};

[[nodiscard]] std::string file_name(std::uint64_t seq);
// Every snapshot in `dir` with a valid header, oldest first.
[[nodiscard]] JournalResult<std::vector<Meta>> list(const std::filesystem::path& dir);
[[nodiscard]] JournalResult<core::Dom> read_dom(const Meta& meta);
// Writes `dom` atomically as the snapshot at `dom.seq()`.
[[nodiscard]] JournalResult<Meta> write(const std::filesystem::path& dir, const core::Dom& dom, std::uint64_t offset,
                                        std::uint64_t prev_offset);

} // namespace snapshot

// The session a fork was made from, after its patch `forked_at`.
struct Parent {
    std::string session_id;
    std::uint64_t forked_at = 0;
    friend bool operator==(const Parent&, const Parent&) = default;
};

struct JournalOptions {
    // Snapshot after this many patches since the last one; 0 never.
    std::uint64_t snapshot_every = 1000;
    // Snapshots kept on disk (at least 1).
    std::size_t keep_snapshots = 2;
};

// A torn tail cut off on open.
struct Truncation {
    std::uint64_t offset = 0;  // new file length
    std::uint64_t dropped_bytes = 0;
    std::uint64_t last_seq = 0;
    friend bool operator==(const Truncation&, const Truncation&) = default;
};

struct SessionInfo {
    std::string id;
    std::optional<Parent> parent;
    std::uint64_t last_seq = 0;
    friend bool operator==(const SessionInfo&, const SessionInfo&) = default;
};

namespace detail {
using Fd = loa::runtime::Fd;
class RecordReader;
struct Recovered;
} // namespace detail

// Patches read from a journal in order. Stops after the first error.
class Patches {
  public:
    explicit Patches(std::unique_ptr<detail::RecordReader> reader);
    Patches(Patches&&) noexcept;
    Patches& operator=(Patches&&) noexcept;
    ~Patches();

    [[nodiscard]] std::optional<JournalResult<core::Patch>> next();

  private:
    std::unique_ptr<detail::RecordReader> reader_;
};

// An open session journal, holding the session's lock. Appends go straight to
// the file; `sync` makes them survive power loss.
class Journal {
  public:
    [[nodiscard]] static JournalResult<Journal> create(const std::filesystem::path& dir, std::string_view session_id,
                                                       JournalOptions options = {});
    // Opens for writing; a torn last record is cut and reported.
    [[nodiscard]] static JournalResult<std::pair<Journal, std::optional<Truncation>>> open(
        const std::filesystem::path& dir, JournalOptions options = {});
    // Reads without locking or repairing.
    [[nodiscard]] static JournalResult<SessionInfo> inspect(const std::filesystem::path& dir);
    [[nodiscard]] static JournalResult<core::Dom> read(const std::filesystem::path& dir);

    Journal(Journal&&) noexcept = default;
    Journal& operator=(Journal&&) noexcept;
    // Best effort fsync of unsynced appends.
    ~Journal();

    [[nodiscard]] const std::string& session_id() const noexcept { return session_id_; }
    [[nodiscard]] const std::optional<Parent>& parent() const noexcept { return parent_; }
    [[nodiscard]] std::uint64_t last_seq() const noexcept { return last_seq_; }
    [[nodiscard]] const std::filesystem::path& dir() const noexcept { return dir_; }
    [[nodiscard]] std::vector<std::uint64_t> snapshot_seqs() const;
    [[nodiscard]] bool has_unsynced() const noexcept { return dirty_; }

    // Appends the patch after `last_seq`; call `sync` for durability.
    [[nodiscard]] JournalResult<void> append(const core::Patch& patch);
    // Appends a patch already applied to `dom`, snapshotting when due.
    [[nodiscard]] JournalResult<void> append_applied(const core::Patch& patch, const core::Dom& dom);
    [[nodiscard]] bool snapshot_due() const noexcept;
    [[nodiscard]] JournalResult<void> sync();
    // Syncs, then writes `dom` (at `last_seq`) as a snapshot.
    [[nodiscard]] JournalResult<void> write_snapshot(const core::Dom& dom);

    // Patches from `from_seq` (1 when 0) to the current end.
    [[nodiscard]] JournalResult<Patches> patches(std::uint64_t from_seq) const;
    // Newest valid snapshot plus the patches after it.
    [[nodiscard]] JournalResult<core::Dom> load() const;
    [[nodiscard]] JournalResult<core::Dom> load_at(std::uint64_t seq) const;

    // Forks after patch `at_seq` into sibling directory `new_session_id`; the
    // fork's first patches set the root's `id`, `parent_session`, `forked_at`.
    [[nodiscard]] JournalResult<Journal> fork(std::uint64_t at_seq, std::string_view new_session_id) const;

  private:
    Journal() = default;
    static Journal create_with(const std::filesystem::path& dir, std::string_view session_id,
                               std::optional<Parent> parent, JournalOptions options);
    static Journal assemble(const std::filesystem::path& dir, detail::Fd file, detail::Fd lock, detail::Recovered found,
                            JournalOptions options);
    static core::Dom replay_at(const std::filesystem::path& path, const std::vector<snapshot::Meta>& snapshots,
                               std::uint64_t data_start, std::uint64_t end, std::uint64_t seq);
    [[nodiscard]] std::uint64_t offset_of(std::uint64_t seq) const;
    void do_append(const core::Patch& patch);
    void do_snapshot(const core::Dom& dom);
    void fill_fork(Journal& fork, core::Dom dom, std::uint64_t cut, std::optional<std::uint64_t> at_record) const;

    std::filesystem::path dir_, path_;
    detail::Fd file_, lock_;
    std::string session_id_;
    std::optional<Parent> parent_;
    JournalOptions options_;
    std::uint64_t data_start_ = 0;  // offset of the first record
    std::uint64_t end_ = 0;         // file length
    std::uint64_t last_seq_ = 0;
    std::optional<std::uint64_t> last_record_;  // offset of the record at `last_seq`
    // Sparse index: record sequence to offset; always holds `(1, data_start)`.
    std::map<std::uint64_t, std::uint64_t> checkpoints_;
    std::vector<snapshot::Meta> snapshots_;  // oldest first
    bool dirty_ = false;
    // A failed write left bytes that could not be cut off again.
    bool damaged_ = false;
    frame::Bytes buf_;
};

// Checks that `id` is safe as a directory name on every platform.
[[nodiscard]] JournalResult<void> validate_session_id(std::string_view id);

} // namespace loa::bus
