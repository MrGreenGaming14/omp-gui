#include "loa/bus/journal.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <sstream>
#include <thread>

#include "bus.pb.h"
#include "loa/bus/bus.hpp"
#include "loa/runtime/fs.hpp"

namespace loa::bus {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view MAGIC{"LOAJRNL\0", 8}, SNAP_MAGIC{"LOASNAP\0", 8}, SNAP_FILE = "snapshot.loas";
constexpr std::uint32_t VERSION = 1, SNAP_VERSION = 2, MAX_RECORD = std::uint32_t{1} << 28;
constexpr std::size_t PREAMBLE = 12, SNAP_PREAMBLE = 20;
constexpr std::uint64_t BATCH_PATCHES = 64;
constexpr auto BATCH_DELAY = std::chrono::milliseconds(200);

std::uint64_t le(std::string_view b, std::size_t at, int n) {
    std::uint64_t v = 0;
    for (int i = n - 1; i >= 0; --i) v = (v << 8) | static_cast<unsigned char>(b[at + i]);
    return v;
}
void put_le(std::string& out, std::uint64_t v, int n) {
    for (int i = 0; i < n; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
std::uint32_t crc(std::string_view b) {
    return static_cast<std::uint32_t>(::crc32(0, reinterpret_cast<const Bytef*>(b.data()), static_cast<uInt>(b.size())));
}
std::string record(std::string_view payload) {
    std::string out;
    put_le(out, payload.size(), 4);
    put_le(out, crc(payload), 4);
    out.append(payload);
    return out;
}
std::string preamble(std::string_view magic, std::uint32_t version) {
    std::string out(magic);
    put_le(out, version, 4);
    return out;
}

std::unexpected<Error> io_fail(const fs::path& path, std::string_view what, int err = errno) {
    return fail(Errc::io, std::format("{} {}: {}", what, path.string(), std::strerror(err)));
}
std::unexpected<Error> corrupt(const fs::path& path, std::uint64_t offset, std::string_view why) {
    return fail(Errc::corrupt, std::format("{} at offset {}: {}", path.string(), offset, why));
}

Result<std::string> slurp(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return errno == ENOENT ? fail(Errc::not_found, "no journal at " + path.string()) : io_fail(path, "reading");
    std::ostringstream ss;
    ss << in.rdbuf();
    return std::move(ss).str();
}

// One record at `at`: its payload, or `nullopt` for a torn tail (runs past the end, or a bad
// checksum on the last record). Damage with data after it is `corrupt`.
Result<std::optional<std::string_view>> read_record(const fs::path& path, std::string_view b, std::uint64_t at) {
    if (at + 8 > b.size()) return std::nullopt;
    const auto len = le(b, at, 4);
    if (len > MAX_RECORD || at + 8 + len > b.size()) return std::nullopt;
    const auto payload = b.substr(at + 8, len);
    if (crc(payload) == le(b, at + 4, 4)) return payload;
    if (at + 8 + len == b.size()) return std::nullopt;
    return corrupt(path, at, "checksum mismatch");
}

struct Scan {
    SessionMeta meta;
    std::uint64_t data_start = 0, end = 0;
    std::vector<std::uint64_t> offsets; // offsets[i] = start of the record after patch i (i = 0: data_start)
    std::vector<core::Patch> patches;   // only when decoded
};

// Reads the header and walks every record. Patch payloads are decoded when `decode`.
Result<Scan> scan(const fs::path& dir, std::string_view b, bool decode) {
    const fs::path path = dir / JOURNAL_FILE;
    if (b.size() < PREAMBLE || b.substr(0, 8) != MAGIC) return fail(Errc::corrupt, path.string() + " isn't a journal");
    if (le(b, 8, 4) != VERSION)
        return fail(Errc::corrupt, std::format("{} has format version {}", path.string(), le(b, 8, 4)));
    auto head = read_record(path, b, PREAMBLE);
    if (!head) return std::unexpected(head.error());
    pb::Header h;
    if (!*head || !h.ParseFromArray((*head)->data(), static_cast<int>((*head)->size())))
        return corrupt(path, PREAMBLE, "bad header");
    Scan s;
    s.meta = {h.session_id(), h.has_parent_session() ? std::optional(h.parent_session()) : std::nullopt,
              h.forked_at(), 0, dir, {}};
    s.data_start = s.end = PREAMBLE + 8 + (*head)->size();
    s.offsets.push_back(s.end);
    for (;;) {
        auto rec = read_record(path, b, s.end);
        if (!rec) return std::unexpected(rec.error());
        if (!*rec) break;
        if (decode || s.end + 8 + (*rec)->size() == b.size()) {
            auto patch = decode_patch({reinterpret_cast<const std::uint8_t*>((*rec)->data()), (*rec)->size()});
            if (!patch) return corrupt(path, s.end, patch.error().msg);
            if (patch->seq != s.meta.last_seq + 1)
                return corrupt(path, s.end, std::format("seq {} after {}", patch->seq, s.meta.last_seq));
            if (decode) s.patches.push_back(std::move(*patch));
        }
        s.meta.last_seq += 1;
        s.end += 8 + (*rec)->size();
        s.offsets.push_back(s.end);
    }
    return s;
}

struct Snap {
    core::Dom dom;
    std::uint64_t offset = 0;
};
std::optional<Snap> read_snapshot(const fs::path& dir) {
    auto b = slurp(dir / SNAP_FILE);
    if (!b || b->size() < SNAP_PREAMBLE || b->substr(0, 8) != SNAP_MAGIC || le(*b, 8, 4) != SNAP_VERSION)
        return std::nullopt;
    auto rec = read_record(dir / SNAP_FILE, *b, SNAP_PREAMBLE);
    if (!rec || !*rec) return std::nullopt;
    auto dom = decode_dom({reinterpret_cast<const std::uint8_t*>((*rec)->data()), (*rec)->size()});
    if (!dom) return std::nullopt;
    return Snap{std::move(*dom), le(*b, 12, 8)};
}

Result<core::Dom> replay(const fs::path& dir, std::string_view b, const Scan& s, std::uint64_t target) {
    core::Dom dom;
    std::uint64_t from = 1;
    if (auto snap = read_snapshot(dir); snap && snap->dom.seq() <= target && snap->dom.seq() <= s.meta.last_seq &&
                                        snap->offset == s.offsets[snap->dom.seq()]) {
        dom = std::move(snap->dom);
        from = dom.seq() + 1;
    }
    for (std::uint64_t seq = from; seq <= target; ++seq) {
        const auto at = s.offsets[seq - 1];
        const auto payload = b.substr(at + 8, s.offsets[seq] - at - 8);
        auto patch = decode_patch({reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()});
        if (!patch) return corrupt(dir / JOURNAL_FILE, at, patch.error().msg);
        if (auto ok = dom.apply(*patch); !ok) return corrupt(dir / JOURNAL_FILE, at, ok.error().msg);
    }
    return dom;
}

Result<int> take_lock(const fs::path& dir) {
    const auto path = dir / "lock";
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return io_fail(path, "opening");
    // Retried briefly, so a forked child that has not exec'd yet doesn't read as another writer.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EINTR) continue;
        const int err = errno;
        if (err != EWOULDBLOCK || std::chrono::steady_clock::now() >= deadline) {
            ::close(fd);
            if (err == EWOULDBLOCK) return fail(Errc::locked, "session " + dir.string() + " is open elsewhere");
            return io_fail(path, "locking", err);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return fd;
}

} // namespace

Result<> Journal::validate_id(std::string_view id) {
    const bool ok = !id.empty() && id.size() <= 128 && id.front() != '.' && std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
               c == '.';
    });
    if (!ok) return fail(Errc::invalid_argument, "invalid session id `" + std::string(id) + "`");
    return {};
}

Journal::Journal(Journal&& o) noexcept
    : snapshot_every(o.snapshot_every), meta_(std::move(o.meta_)), fd_(std::exchange(o.fd_, -1)),
      lock_(std::exchange(o.lock_, -1)), sync_(o.sync_), data_start_(o.data_start_), end_(o.end_),
      snap_seq_(o.snap_seq_), pending_(std::exchange(o.pending_, 0)), oldest_(o.oldest_) {}

Journal& Journal::operator=(Journal&& o) noexcept {
    if (this != &o) {
        this->~Journal();
        new (this) Journal(std::move(o));
    }
    return *this;
}

Journal::~Journal() {
    if (fd_ >= 0) {
        if (pending_) ::fsync(fd_);
        ::close(fd_);
    }
    if (lock_ >= 0) ::close(lock_);
}

Result<Journal> Journal::create(const fs::path& dir, const SessionMeta& meta, Sync sync) {
    if (auto ok = validate_id(meta.id); !ok) return std::unexpected(ok.error());
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return fail(Errc::io, "creating " + dir.string() + ": " + ec.message());
    auto lock = take_lock(dir);
    if (!lock) return std::unexpected(lock.error());
    Journal j;
    j.lock_ = *lock;
    const auto path = dir / JOURNAL_FILE;
    j.fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (j.fd_ < 0) {
        if (errno == EEXIST) return fail(Errc::already_exists, "session " + meta.id + " exists");
        return io_fail(path, "creating");
    }
    pb::Header h;
    h.set_session_id(meta.id);
    if (meta.parent) h.set_parent_session(*meta.parent);
    if (meta.forked_at) h.set_forked_at(meta.forked_at);
    const std::string bytes = preamble(MAGIC, VERSION) + record(h.SerializeAsString());
    j.meta_ = {meta.id, meta.parent, meta.forked_at, 0, dir, {}};
    j.sync_ = sync;
    if (auto ok = j.write_raw(bytes); !ok) return std::unexpected(ok.error());
    j.data_start_ = j.end_ = bytes.size();
    j.pending_ = 1;
    if (auto ok = j.sync(); !ok) return std::unexpected(ok.error());
    return j;
}

Result<Journal> Journal::open(const fs::path& dir, Sync sync) {
    auto lock = take_lock(dir);
    if (!lock) return std::unexpected(lock.error());
    Journal j;
    j.lock_ = *lock;
    j.sync_ = sync;
    const auto path = dir / JOURNAL_FILE;
    auto bytes = slurp(path);
    if (!bytes) return std::unexpected(bytes.error());
    auto s = scan(dir, *bytes, false);
    if (!s) return std::unexpected(s.error());
    j.fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (j.fd_ < 0) return io_fail(path, "opening");
    if (s->end < bytes->size()) { // torn tail
        if (::ftruncate(j.fd_, static_cast<off_t>(s->end)) != 0 || ::fsync(j.fd_) != 0) return io_fail(path, "truncating");
    }
    if (::lseek(j.fd_, static_cast<off_t>(s->end), SEEK_SET) < 0) return io_fail(path, "seeking");
    j.meta_ = std::move(s->meta);
    j.data_start_ = s->data_start;
    j.end_ = s->end;
    if (auto snap = read_snapshot(dir); snap && snap->dom.seq() <= j.meta_.last_seq) j.snap_seq_ = snap->dom.seq();
    return j;
}

Result<SessionMeta> Journal::inspect(const fs::path& dir) {
    auto bytes = slurp(dir / JOURNAL_FILE);
    if (!bytes) return std::unexpected(bytes.error());
    auto s = scan(dir, *bytes, false);
    if (!s) return std::unexpected(s.error());
    return std::move(s->meta);
}

Result<core::Dom> Journal::read_dom(const fs::path& dir, std::optional<std::uint64_t> at_seq) {
    auto bytes = slurp(dir / JOURNAL_FILE);
    if (!bytes) return std::unexpected(bytes.error());
    auto s = scan(dir, *bytes, false);
    if (!s) return std::unexpected(s.error());
    const auto target = at_seq.value_or(s->meta.last_seq);
    if (target > s->meta.last_seq) return fail(Errc::not_found, std::format("no patch {} in {}", target, dir.string()));
    return replay(dir, *bytes, *s, target);
}

Result<std::vector<SessionMeta>> Journal::list(const fs::path& root) {
    std::vector<SessionMeta> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (!entry.is_directory() || !fs::exists(entry.path() / JOURNAL_FILE)) continue;
        auto meta = inspect(entry.path());
        if (meta) out.push_back(std::move(*meta));
        else out.push_back({entry.path().filename().string(), {}, 0, 0, entry.path(), meta.error().msg});
    }
    if (ec && ec != std::errc::no_such_file_or_directory) return fail(Errc::io, "listing " + root.string() + ": " + ec.message());
    std::ranges::sort(out, {}, &SessionMeta::id);
    return out;
}

Result<> Journal::remove(const fs::path& dir) {
    auto lock = take_lock(dir);
    if (!lock) return std::unexpected(lock.error());
    std::error_code ec;
    fs::remove_all(dir, ec);
    ::close(*lock);
    if (ec) return fail(Errc::io, "removing " + dir.string() + ": " + ec.message());
    return {};
}

Result<> Journal::write_raw(std::string_view bytes) {
    while (!bytes.empty()) {
        const auto n = ::write(fd_, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            const int err = errno;
            // Cut a partial record so the file stays a clean prefix.
            (void)::ftruncate(fd_, static_cast<off_t>(end_));
            (void)::lseek(fd_, static_cast<off_t>(end_), SEEK_SET);
            return io_fail(meta_.dir / JOURNAL_FILE, "writing", err);
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

Result<> Journal::append(const core::Patch& patch, const core::Dom* applied) {
    if (patch.seq != meta_.last_seq + 1)
        return fail(Errc::invalid_argument, std::format("patch {} appended after {}", patch.seq, meta_.last_seq));
    const auto payload = encode_patch(patch);
    const std::string rec = record({reinterpret_cast<const char*>(payload.data()), payload.size()});
    if (auto ok = write_raw(rec); !ok) return ok;
    end_ += rec.size();
    meta_.last_seq = patch.seq;
    if (pending_++ == 0) oldest_ = std::chrono::steady_clock::now();
    const bool due = sync_ == Sync::every_frame ||
                     (sync_ == Sync::batch &&
                      (pending_ >= BATCH_PATCHES || std::chrono::steady_clock::now() - oldest_ >= BATCH_DELAY));
    if (due)
        if (auto ok = sync(); !ok) return ok;
    if (applied && snapshot_every && patch.seq - snap_seq_ >= snapshot_every) return snapshot(*applied);
    return {};
}

Result<> Journal::sync() {
    if (pending_ == 0) return {};
    if (::fsync(fd_) != 0) return io_fail(meta_.dir / JOURNAL_FILE, "syncing");
    pending_ = 0;
    return {};
}

Result<> Journal::snapshot(const core::Dom& dom) {
    if (dom.seq() != meta_.last_seq)
        return fail(Errc::invalid_argument, std::format("snapshot at {} of a journal at {}", dom.seq(), meta_.last_seq));
    if (auto ok = sync(); !ok) return ok;
    std::string bytes = preamble(SNAP_MAGIC, SNAP_VERSION);
    put_le(bytes, end_, 8);
    const auto body = encode_dom(dom);
    bytes += record({reinterpret_cast<const char*>(body.data()), body.size()});
    if (auto ok = runtime::fs::write_atomic(meta_.dir / SNAP_FILE, bytes); !ok) return std::unexpected(ok.error());
    snap_seq_ = dom.seq();
    return {};
}

Result<std::vector<core::Patch>> Journal::read(std::uint64_t from_seq) const {
    auto bytes = slurp(meta_.dir / JOURNAL_FILE);
    if (!bytes) return std::unexpected(bytes.error());
    auto s = scan(meta_.dir, std::string_view(*bytes).substr(0, end_), true);
    if (!s) return std::unexpected(s.error());
    const auto skip = std::min<std::uint64_t>(from_seq ? from_seq - 1 : 0, s->patches.size());
    s->patches.erase(s->patches.begin(), s->patches.begin() + static_cast<std::ptrdiff_t>(skip));
    return std::move(s->patches);
}

Result<core::Dom> Journal::load(std::optional<std::uint64_t> at_seq) const { return read_dom(meta_.dir, at_seq); }

Result<> Journal::truncate(std::uint64_t seq) {
    if (seq >= meta_.last_seq) return {};
    auto bytes = slurp(meta_.dir / JOURNAL_FILE);
    if (!bytes) return std::unexpected(bytes.error());
    auto s = scan(meta_.dir, std::string_view(*bytes).substr(0, end_), false);
    if (!s) return std::unexpected(s.error());
    const auto cut = s->offsets[seq];
    if (::ftruncate(fd_, static_cast<off_t>(cut)) != 0 || ::fsync(fd_) != 0 ||
        ::lseek(fd_, static_cast<off_t>(cut), SEEK_SET) < 0)
        return io_fail(meta_.dir / JOURNAL_FILE, "truncating");
    end_ = cut;
    meta_.last_seq = seq;
    pending_ = 0;
    if (snap_seq_ > seq) {
        std::error_code ec;
        fs::remove(meta_.dir / SNAP_FILE, ec);
        snap_seq_ = 0;
    }
    return {};
}

Result<Journal> Journal::fork(std::uint64_t at_seq, std::string_view new_id) const {
    if (at_seq > meta_.last_seq) return fail(Errc::not_found, std::format("no patch {} to fork at", at_seq));
    auto bytes = slurp(meta_.dir / JOURNAL_FILE);
    if (!bytes) return std::unexpected(bytes.error());
    auto s = scan(meta_.dir, std::string_view(*bytes).substr(0, end_), false);
    if (!s) return std::unexpected(s.error());
    auto dom = replay(meta_.dir, *bytes, *s, at_seq);
    if (!dom) return std::unexpected(dom.error());
    auto fork = create(meta_.dir.parent_path() / new_id, {std::string(new_id), meta_.id, at_seq, 0, {}, {}}, sync_);
    if (!fork) return std::unexpected(fork.error());
    const auto shared = std::string_view(*bytes).substr(data_start_, s->offsets[at_seq] - data_start_);
    if (auto ok = fork->write_raw(shared); !ok) return std::unexpected(ok.error());
    fork->end_ += shared.size();
    fork->meta_.last_seq = at_seq;
    fork->pending_ = 1;
    if (const core::Node* root = dom->root()) {
        const auto forked = static_cast<std::int64_t>(std::min<std::uint64_t>(at_seq, std::numeric_limits<std::int64_t>::max()));
        core::Draft drafts[] = {core::Draft::set(root->id, std::string(core::attr::ID), std::string(new_id)),
                                core::Draft::set(root->id, std::string(core::attr::PARENT_SESSION), meta_.id),
                                core::Draft::set(root->id, std::string(core::attr::FORKED_AT), forked)};
        for (auto& draft : drafts) {
            auto patch = dom->commit(std::move(draft), core::now_ms());
            if (!patch) return std::unexpected(patch.error());
            if (auto ok = fork->append(*patch); !ok) return std::unexpected(ok.error());
        }
    }
    if (auto ok = fork->last_seq() ? fork->snapshot(*dom) : fork->sync(); !ok) return std::unexpected(ok.error());
    return fork;
}

} // namespace loa::bus
