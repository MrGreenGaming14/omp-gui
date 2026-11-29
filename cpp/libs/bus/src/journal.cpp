#include "loa/bus/journal.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <limits>
#include <new>

#include "journal_io.hpp"
#include "loa/core/schema.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/time.hpp"

namespace loa::bus {

namespace je = journal_error;
using detail::Fd;
using detail::guard;
using detail::raise;
using detail::raise_io;

namespace {

// Writes all of `bytes` to `fd`. Returns errno on failure.
int write_all(int fd, std::span<const std::uint8_t> bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? errno : EIO;
        bytes = bytes.subspan(static_cast<std::size_t>(n));
    }
    return 0;
}

void sync_dir(const std::filesystem::path& dir) {
    if (auto ok = loa::runtime::fs::sync_dir(dir); !ok) raise_io(dir, ok.error());
}

void remove_temp_files(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    std::vector<std::filesystem::path> doomed;
    for (; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name.ends_with(".tmp") || name.starts_with(".tmp")) doomed.push_back(it->path());
    }
    if (ec) raise_io(dir, ec.value());
    for (const auto& p : doomed)
        if (std::filesystem::remove(p, ec); ec) raise_io(p, ec.value());
}

void check_session_id(std::string_view id) {
    const bool ok = !id.empty() && id.size() <= 128 && id.front() != '.' &&
                    std::all_of(id.begin(), id.end(), [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                               c == '-' || c == '_' || c == '.';
                    });
    if (!ok) raise(je::InvalidSessionId{std::string(id)});
}

core::Dom replay(const std::filesystem::path& path, std::uint64_t end, core::Dom dom, std::uint64_t offset,
                 std::uint64_t target) {
    detail::RecordReader reader(path, offset, end, dom.seq() + 1);
    while (dom.seq() < target) {
        const auto patch = reader.expect_patch(target);
        if (auto a = dom.apply(patch); !a) raise(je::Apply{patch.seq, a.error()});
    }
    return dom;
}

} // namespace

JournalResult<void> validate_session_id(std::string_view id) {
    return guard([&] { check_session_id(id); });
}

Patches::Patches(std::unique_ptr<detail::RecordReader> reader) : reader_(std::move(reader)) {}
Patches::Patches(Patches&&) noexcept = default;
Patches& Patches::operator=(Patches&&) noexcept = default;
Patches::~Patches() = default;

std::optional<JournalResult<core::Patch>> Patches::next() {
    if (!reader_) return std::nullopt;
    auto p = guard([&] { return reader_->next_patch(); });
    if (!p) {
        reader_.reset();
        return JournalResult<core::Patch>(std::unexpected(std::move(p.error())));
    }
    if (!*p) return std::nullopt;
    return JournalResult<core::Patch>(std::move(**p));
}

Journal& Journal::operator=(Journal&& other) noexcept {
    if (this != &other) {
        this->~Journal();
        new (this) Journal(std::move(other));
        other.dirty_ = false;
    }
    return *this;
}

Journal::~Journal() {
    // Best effort: callers that need to know call `sync` first.
    if (dirty_ && file_) ::fdatasync(file_.fd);
}

JournalResult<Journal> Journal::create(const std::filesystem::path& dir, std::string_view session_id,
                                       JournalOptions options) {
    return guard([&] { return create_with(dir, session_id, std::nullopt, options); });
}

Journal Journal::create_with(const std::filesystem::path& dir, std::string_view session_id,
                             std::optional<Parent> parent, JournalOptions options) {
    check_session_id(session_id);
    if (::mkdir(dir.c_str(), 0777) != 0) {
        if (errno == EEXIST) raise(je::Exists{std::string(session_id)});
        raise_io(dir);
    }
    auto lock = detail::lock(dir);
    const auto path = dir / JOURNAL_FILE;
    detail::Header header{std::string(session_id), std::nullopt, std::nullopt};
    if (parent) {
        header.parent_session = parent->session_id;
        header.forked_at = parent->forked_at;
    }
    const auto bytes = detail::write_header(header);
    Fd file(::open(path.c_str(), O_RDWR | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC, 0666));
    if (!file) raise_io(path);
    if (int err = write_all(file.fd, bytes)) raise_io(path, err);
    if (::fsync(file.fd) != 0) raise_io(path);
    sync_dir(dir);
    if (const auto root = dir.parent_path(); !root.empty()) sync_dir(root);
    const std::uint64_t data_start = bytes.size();
    detail::Recovered found{std::string(session_id), std::move(parent), data_start, data_start, data_start, 0,
                            std::nullopt, {{1, data_start}}, {}};
    return assemble(dir, std::move(file), std::move(lock), std::move(found), options);
}

Journal Journal::assemble(const std::filesystem::path& dir, Fd file, Fd lock, detail::Recovered found,
                          JournalOptions options) {
    Journal j;
    j.dir_ = dir;
    j.path_ = dir / JOURNAL_FILE;
    j.file_ = std::move(file);
    j.lock_ = std::move(lock);
    j.session_id_ = std::move(found.session_id);
    j.parent_ = std::move(found.parent);
    j.options_ = options;
    j.data_start_ = found.data_start;
    j.end_ = found.end;
    j.last_seq_ = found.last_seq;
    j.last_record_ = found.last_record;
    j.checkpoints_ = std::move(found.checkpoints);
    j.snapshots_ = std::move(found.snapshots);
    return j;
}

JournalResult<std::pair<Journal, std::optional<Truncation>>> Journal::open(const std::filesystem::path& dir,
                                                                           JournalOptions options) {
    return guard([&] {
        auto lock = detail::lock(dir);
        auto found = detail::recover(dir);
        const auto path = dir / JOURNAL_FILE;
        std::optional<Truncation> truncation;
        if (found.end < found.file_len) {
            if (int err = detail::truncate_file(path, found.end)) raise_io(path, err);
            truncation = Truncation{found.end, found.file_len - found.end, found.last_seq};
        }
        Fd file(::open(path.c_str(), O_RDWR | O_APPEND | O_CLOEXEC));
        if (!file) raise_io(path);
        remove_temp_files(dir);
        return std::pair{assemble(dir, std::move(file), std::move(lock), std::move(found), options), truncation};
    });
}

JournalResult<SessionInfo> Journal::inspect(const std::filesystem::path& dir) {
    return guard([&] {
        auto found = detail::recover(dir);
        return SessionInfo{std::move(found.session_id), std::move(found.parent), found.last_seq};
    });
}

JournalResult<core::Dom> Journal::read(const std::filesystem::path& dir) {
    return guard([&] {
        auto found = detail::recover(dir);
        return replay_at(dir / JOURNAL_FILE, found.snapshots, found.data_start, found.end, found.last_seq);
    });
}

std::vector<std::uint64_t> Journal::snapshot_seqs() const {
    std::vector<std::uint64_t> out;
    for (const auto& m : snapshots_) out.push_back(m.seq);
    return out;
}

void Journal::do_append(const core::Patch& patch) {
    if (damaged_) raise(je::Corrupt{path_, end_, "an earlier failed write left a partial record; reopen the journal"});
    if (patch.seq != last_seq_ + 1) raise(je::SequenceGap{last_seq_, patch.seq});
    detail::encode_record(patch, buf_);
    if (int err = write_all(file_.fd, buf_)) {
        // Cut a partial record so the file ends on a record boundary. If that
        // fails too, refuse further appends: they would turn a torn tail into
        // mid-file damage.
        damaged_ = detail::truncate_file(path_, end_) != 0;
        raise_io(path_, err);
    }
    if ((patch.seq - 1) % frame::checkpoint_every == 0) checkpoints_.insert_or_assign(patch.seq, end_);
    last_record_ = end_;
    end_ += buf_.size();
    last_seq_ = patch.seq;
    dirty_ = true;
}

JournalResult<void> Journal::append(const core::Patch& patch) {
    return guard([&] { do_append(patch); });
}

JournalResult<void> Journal::append_applied(const core::Patch& patch, const core::Dom& dom) {
    return guard([&] {
        if (dom.seq() != patch.seq) raise(je::DomMismatch{dom.seq(), patch.seq});
        do_append(patch);
        if (snapshot_due()) do_snapshot(dom);
    });
}

bool Journal::snapshot_due() const noexcept {
    const std::uint64_t last = snapshots_.empty() ? 0 : snapshots_.back().seq;
    return options_.snapshot_every > 0 && last_seq_ - last >= options_.snapshot_every;
}

JournalResult<void> Journal::sync() {
    if (dirty_) {
        if (::fdatasync(file_.fd) != 0) return std::unexpected(detail::io_error(path_, errno));
        dirty_ = false;
    }
    return {};
}

void Journal::do_snapshot(const core::Dom& dom) {
    // `last_record` is set whenever `last_seq` is above 0.
    if (!last_record_ || dom.seq() != last_seq_) raise(je::DomMismatch{dom.seq(), last_seq_});
    if (!snapshots_.empty() && snapshots_.back().seq == last_seq_) return;
    detail::take(sync());
    auto meta = detail::take(snapshot::write(dir_, dom, end_, *last_record_));
    checkpoints_.insert_or_assign(meta.seq + 1, meta.offset);
    snapshots_.push_back(std::move(meta));
    while (snapshots_.size() > std::max<std::size_t>(options_.keep_snapshots, 1)) {
        auto old = std::move(snapshots_.front());
        snapshots_.erase(snapshots_.begin());
        if (::unlink(old.path.c_str()) != 0 && errno != ENOENT) raise_io(old.path);
    }
}

JournalResult<void> Journal::write_snapshot(const core::Dom& dom) {
    return guard([&] { do_snapshot(dom); });
}

JournalResult<Patches> Journal::patches(std::uint64_t from_seq) const {
    return guard([&] {
        const std::uint64_t from = std::max<std::uint64_t>(from_seq, 1);
        if (from > last_seq_ + 1) raise(je::OutOfRange{from, last_seq_});
        return Patches(std::make_unique<detail::RecordReader>(path_, offset_of(from), end_, from));
    });
}

JournalResult<core::Dom> Journal::load() const { return load_at(last_seq_); }

JournalResult<core::Dom> Journal::load_at(std::uint64_t seq) const {
    return guard([&] {
        if (seq > last_seq_) raise(je::OutOfRange{seq, last_seq_});
        return replay_at(path_, snapshots_, data_start_, end_, seq);
    });
}

// A damaged snapshot falls back to the one before it, finally to a full replay.
core::Dom Journal::replay_at(const std::filesystem::path& path, const std::vector<snapshot::Meta>& snapshots,
                             std::uint64_t data_start, std::uint64_t end, std::uint64_t seq) {
    for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it) {
        if (it->seq > seq) continue;
        auto dom = snapshot::read_dom(*it);
        if (!dom) continue;
        auto replayed = guard([&] { return replay(path, end, std::move(*dom), it->offset, seq); });
        if (replayed) return std::move(*replayed);
    }
    return replay(path, end, core::Dom{}, data_start, seq);
}

std::uint64_t Journal::offset_of(std::uint64_t seq) const {
    if (seq == last_seq_ + 1) return end_;
    if (seq == last_seq_ && last_record_) return *last_record_;
    auto it = checkpoints_.upper_bound(seq);
    if (it == checkpoints_.begin()) raise(je::OutOfRange{seq, last_seq_});
    --it;
    detail::RecordReader reader(path_, it->second, end_, it->first);
    while (reader.next_seq < seq) (void)reader.expect_patch(seq);
    return reader.offset;
}

JournalResult<Journal> Journal::fork(std::uint64_t at_seq, std::string_view new_session_id) const {
    return guard([&] {
        check_session_id(new_session_id);
        auto dom = detail::take(load_at(at_seq));
        const auto cut = offset_of(at_seq + 1);
        std::optional<std::uint64_t> at_record;
        if (at_seq > 0) at_record = offset_of(at_seq);
        const auto dir = dir_.parent_path() / std::string(new_session_id);
        auto fork = create_with(dir, new_session_id, Parent{session_id_, at_seq}, options_);
        try {
            fill_fork(fork, std::move(dom), cut, at_record);
        } catch (detail::Raised&) {
            // Leave no half made session behind; close the fork first.
            { auto closed = std::move(fork); }
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            throw;
        }
        return fork;
    });
}

void Journal::fill_fork(Journal& fork, core::Dom dom, std::uint64_t cut, std::optional<std::uint64_t> at_record) const {
    const std::uint64_t len = cut - data_start_;
    Fd src(::open(path_.c_str(), O_RDONLY | O_CLOEXEC));
    if (!src) raise_io(path_);
    std::vector<std::uint8_t> chunk(64 * 1024);
    std::uint64_t copied = 0;
    while (copied < len) {
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(chunk.size(), len - copied));
        const ssize_t n = ::pread(src.fd, chunk.data(), want, static_cast<off_t>(data_start_ + copied));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) raise_io(path_);
        if (n == 0) break;
        if (int err = write_all(fork.file_.fd, std::span(chunk).first(static_cast<std::size_t>(n))))
            raise_io(fork.path_, err);
        copied += static_cast<std::uint64_t>(n);
    }
    if (copied != len) raise(je::Corrupt{path_, data_start_ + copied, "journal shrank while forking"});
    const auto shift = [&](std::uint64_t offset) { return offset - data_start_ + fork.data_start_; };
    const std::uint64_t at_seq = dom.seq();
    for (auto it = checkpoints_.begin(); it != checkpoints_.end() && it->first <= at_seq; ++it)
        fork.checkpoints_.insert_or_assign(it->first, shift(it->second));
    fork.end_ = shift(cut);
    fork.last_seq_ = at_seq;
    fork.last_record_ = at_record ? std::optional(shift(*at_record)) : std::nullopt;
    fork.dirty_ = true;
    if (const core::Node* root = dom.root()) {
        const core::NodeId id = root->id;
        const auto forked_at =
            static_cast<std::int64_t>(std::min<std::uint64_t>(at_seq, std::numeric_limits<std::int64_t>::max()));
        core::Draft drafts[] = {
            core::Draft::set(id, std::string(core::attr::ID), core::Value(fork.session_id_)),
            core::Draft::set(id, std::string(core::attr::PARENT_SESSION), core::Value(session_id_)),
            core::Draft::set(id, std::string(core::attr::FORKED_AT), core::Value(forked_at)),
        };
        const std::int64_t ts = loa::runtime::time::now_ms();
        for (auto& draft : drafts) {
            auto patch = dom.commit(std::move(draft), ts);
            if (!patch) raise(je::Apply{dom.seq() + 1, patch.error()});
            fork.do_append(*patch);
        }
    }
    if (fork.last_seq_ > 0) fork.do_snapshot(dom);
    else detail::take(fork.sync());
}

} // namespace loa::bus
