#include "journal_io.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <format>
#include <thread>

#include "loa/bus/proto.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/proto.hpp"

namespace loa::bus {

namespace wire = loa::runtime::proto;
namespace je = journal_error;
using detail::raise;
using detail::raise_io;

namespace {

constexpr frame::Magic journal_magic{'L', 'O', 'A', 'J', 'R', 'N', 'L', 0};
constexpr std::uint32_t header_max_len = 64 * 1024;

// Snapshot layout: preamble `LOASNAP\0` + version 1, then seq, journal offset
// of the next record, offset of the record at `seq`, body length (u64 LE),
// body crc32 and header crc32 (u32 LE); a `proto::Dom` body follows.
constexpr frame::Magic snap_magic{'L', 'O', 'A', 'S', 'N', 'A', 'P', 0};
constexpr std::uint32_t snap_version = 1;
constexpr std::size_t snap_header_len = 52;
constexpr std::string_view snap_prefix = "snap-";
constexpr std::string_view snap_suffix = ".loas";

// Every directory entry of `dir`, raising listing errors.
std::vector<std::filesystem::path> entries(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    for (; !ec && it != end; it.increment(ec)) out.push_back(it->path());
    if (ec) raise_io(dir, ec.value());
    return out;
}

std::optional<snapshot::Meta> read_snap_header(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) raise_io(path);
    std::array<std::uint8_t, snap_header_len> h{};
    if (!in.read(reinterpret_cast<char*>(h.data()), h.size())) {
        if (in.eof()) return std::nullopt;
        raise_io(path, EIO);
    }
    const auto pre = frame::preamble(snap_magic, snap_version);
    if (!std::equal(pre.begin(), pre.end(), h.begin()) || frame::le_u32(h, 48) != frame::crc32(std::span(h).first(48)))
        return std::nullopt;
    snapshot::Meta meta{path, frame::le_u64(h, 12), frame::le_u64(h, 20), frame::le_u64(h, 28), frame::le_u64(h, 36),
                        frame::le_u32(h, 44)};
    if (meta.seq > 0 && meta.prev_offset < meta.offset) return meta;
    return std::nullopt;
}

std::vector<snapshot::Meta> list_snapshots(const std::filesystem::path& dir) {
    std::vector<snapshot::Meta> out;
    for (const auto& p : entries(dir)) {
        const std::string name = p.filename().string();
        if (!name.starts_with(snap_prefix) || !name.ends_with(snap_suffix) ||
            name.size() < snap_prefix.size() + snap_suffix.size())
            continue;
        const std::string_view digits(name.data() + snap_prefix.size(), name.size() - snap_prefix.size() - snap_suffix.size());
        std::uint64_t seq = 0;
        const auto [ptr, err] = std::from_chars(digits.data(), digits.data() + digits.size(), seq);
        if (digits.empty() || err != std::errc{} || ptr != digits.data() + digits.size()) continue;
        if (auto meta = read_snap_header(p)) out.push_back(std::move(*meta));
    }
    std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.seq < b.seq; });
    return out;
}

detail::Header decode_header(std::span<const std::uint8_t> bytes, const std::filesystem::path& path) {
    const auto corrupt = [&] { raise(je::CorruptHeader{path}); };
    detail::Header h;
    wire::Reader r(bytes);
    while (!r.done()) {
        auto tag = r.tag();
        if (!tag) corrupt();
        if ((tag->field == 1 || tag->field == 2) && tag->type == wire::WireType::len) {
            auto s = r.len();
            if (!s) corrupt();
            std::string v(s->begin(), s->end());
            if (tag->field == 1) h.session_id = std::move(v);
            else h.parent_session = std::move(v);
        } else if (tag->field == 3 && tag->type == wire::WireType::varint) {
            auto v = r.varint();
            if (!v) corrupt();
            h.forked_at = *v;
        } else if ((tag->field >= 1 && tag->field <= 3) || !r.skip(*tag)) {
            corrupt();
        }
    }
    return h;
}

std::pair<detail::Header, std::uint64_t> read_header(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) raise_io(path);
    std::array<std::uint8_t, frame::preamble_len + frame::header_len> fixed{};
    if (!in.read(reinterpret_cast<char*>(fixed.data()), fixed.size())) {
        if (in.eof()) raise(je::NotAJournal{path});
        raise_io(path);
    }
    if (!std::equal(journal_magic.begin(), journal_magic.end(), fixed.begin())) raise(je::NotAJournal{path});
    const std::uint32_t found = frame::le_u32(fixed, 8);
    if (found != FORMAT_VERSION) raise(je::UnsupportedVersion{path, found, FORMAT_VERSION});
    const std::uint32_t len = frame::le_u32(fixed, frame::preamble_len);
    frame::Bytes bytes(len <= header_max_len ? len : 0);
    if (len > header_max_len || !in.read(reinterpret_cast<char*>(bytes.data()), len) ||
        frame::crc32(bytes) != frame::le_u32(fixed, frame::preamble_len + 4))
        raise(je::CorruptHeader{path});
    return {decode_header(bytes, path), std::uint64_t{fixed.size() + bytes.size()}};
}

// True when every byte from `offset` to the end of the file is zero.
bool zeros_from(const std::filesystem::path& path, std::uint64_t offset) {
    std::ifstream in(path, std::ios::binary);
    if (!in) raise_io(path);
    in.seekg(static_cast<std::streamoff>(offset));
    std::array<char, 8192> chunk{};
    while (in) {
        in.read(chunk.data(), chunk.size());
        if (!std::all_of(chunk.begin(), chunk.begin() + in.gcount(), [](char c) { return c == 0; })) return false;
    }
    if (in.bad()) raise_io(path, EIO);
    return true;
}

struct Scan {
    std::uint64_t end = 0;
    std::uint64_t last_seq = 0;
    std::optional<std::uint64_t> last_record;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> checkpoints;
};

// Checks every record from `start` to `file_len`. A damaged record is a torn
// tail when only zeros follow it, or when its length runs past the file end.
Scan scan(const std::filesystem::path& path, std::uint64_t file_len, std::uint64_t start, std::uint64_t next_seq) {
    detail::RecordReader reader(path, start, file_len, next_seq);
    Scan out{start, next_seq - 1, std::nullopt, {}};
    while (reader.offset < file_len) {
        const std::uint64_t off = reader.offset;
        const auto f = reader.read();
        std::uint64_t tail_from = 0;
        std::string reason;
        switch (f.kind) {
        case frame::Kind::whole: {
            const auto patch = reader.accept(f.len);
            if ((patch.seq - 1) % frame::checkpoint_every == 0) out.checkpoints.emplace_back(patch.seq, off);
            out.end = reader.offset;
            out.last_seq = patch.seq;
            out.last_record = off;
            continue;
        }
        case frame::Kind::short_: return out;
        // A bad length tells nothing about where the record ends.
        case frame::Kind::bad_len:
            tail_from = off;
            reason = std::format("bad record length {}", f.len);
            break;
        case frame::Kind::bad_crc:
            tail_from = off + frame::header_len + f.len;
            reason = "checksum mismatch";
            break;
        }
        if (zeros_from(path, tail_from)) return out;
        raise(reader.corrupt(std::move(reason)));
    }
    return out;
}

// The seq and end offset of the whole, valid record at `offset`, if any.
std::optional<std::pair<std::uint64_t, std::uint64_t>> probe(const std::filesystem::path& path, std::uint64_t offset,
                                                             std::uint64_t file_len) {
    if (offset >= file_len) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in) raise_io(path);
    if (!in.seekg(static_cast<std::streamoff>(offset))) raise_io(path, EIO);
    frame::Bytes buf;
    auto f = frame::read(in, file_len - offset, buf);
    if (!f) raise_io(path, f.error());
    if (f->kind != frame::Kind::whole) return std::nullopt;
    auto patch = proto::decode_patch(buf);
    if (!patch) return std::nullopt;
    return std::pair{patch->seq, offset + frame::header_len + f->len};
}

} // namespace

std::string snapshot::file_name(std::uint64_t seq) { return std::format("{}{:020}{}", snap_prefix, seq, snap_suffix); }

JournalResult<std::vector<snapshot::Meta>> snapshot::list(const std::filesystem::path& dir) {
    return detail::guard([&] { return list_snapshots(dir); });
}

JournalResult<core::Dom> snapshot::read_dom(const Meta& meta) {
    return detail::guard([&] {
        const auto& path = meta.path;
        const auto corrupt = [&](std::string reason) { raise(je::Corrupt{path, 0, std::move(reason)}); };
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) raise_io(path);
        if (static_cast<std::uint64_t>(in.tellg()) != snap_header_len + meta.body_len)
            corrupt("body length doesn't match the file");
        frame::Bytes body(meta.body_len);
        in.seekg(static_cast<std::streamoff>(snap_header_len));
        if (!in.read(reinterpret_cast<char*>(body.data()), static_cast<std::streamsize>(body.size())))
            corrupt("file shorter than its header");
        if (frame::crc32(body) != meta.body_crc) corrupt("body checksum mismatch");
        auto dom = proto::decode_dom(body);
        if (!dom) raise(je::Proto{proto::to_error(dom.error())});
        if (dom->seq() != meta.seq) corrupt("body seq differs from header");
        return std::move(*dom);
    });
}

JournalResult<snapshot::Meta> snapshot::write(const std::filesystem::path& dir, const core::Dom& dom,
                                              std::uint64_t offset, std::uint64_t prev_offset) {
    const auto body = proto::encode_dom(dom);
    const std::uint64_t body_len = body.size(), seq = dom.seq();
    const std::uint32_t body_crc = frame::crc32(body);
    const auto pre = frame::preamble(snap_magic, snap_version);
    frame::Bytes buf(pre.begin(), pre.end());
    buf.reserve(snap_header_len + body.size());
    const auto put_le = [&](std::uint64_t v, int bytes) {
        for (int k = 0; k < bytes; ++k) buf.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
    };
    for (std::uint64_t field : {seq, offset, prev_offset, body_len}) put_le(field, 8);
    put_le(body_crc, 4);
    put_le(frame::crc32(buf), 4);
    buf.insert(buf.end(), body.begin(), body.end());
    const auto path = dir / file_name(seq);
    auto ok = loa::runtime::fs::write_atomic(path, std::string_view(reinterpret_cast<const char*>(buf.data()), buf.size()));
    if (!ok) return std::unexpected(JournalError(je::Io{path, ok.error().to_string()}));
    return Meta{path, seq, offset, prev_offset, body_len, body_crc};
}

namespace detail {

JournalError io_error(const std::filesystem::path& path, int err) {
    return je::Io{path, std::format("{} (os error {})", std::strerror(err), err)};
}

void raise_io(const std::filesystem::path& path, int err) { raise(io_error(path, err)); }
void raise_io(const std::filesystem::path& path, const loa::Error& err) { raise(je::Io{path, err.to_string()}); }

Fd lock(const std::filesystem::path& dir) {
    const auto path = dir / "lock";
    Fd file(::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666));
    if (!file) raise_io(path);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    for (;;) {
        if (::flock(file.fd, LOCK_EX | LOCK_NB) == 0) return file;
        const int err = errno;
        if (err == EINTR) continue;
        if (err != EWOULDBLOCK) raise_io(path, err);
        if (std::chrono::steady_clock::now() >= deadline) raise(je::Locked{dir});
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

int truncate_file(const std::filesystem::path& path, std::uint64_t len) {
    Fd file(::open(path.c_str(), O_WRONLY | O_CLOEXEC));
    if (!file || ::ftruncate(file.fd, static_cast<off_t>(len)) != 0 || ::fsync(file.fd) != 0) return errno;
    return 0;
}

frame::Bytes write_header(const Header& h) {
    const auto pre = frame::preamble(journal_magic, FORMAT_VERSION);
    frame::Bytes bytes(pre.begin(), pre.end());
    // A header is far below the record limit.
    (void)frame::put(bytes, [&](frame::Bytes& b) {
        wire::put_str(b, 1, h.session_id);
        if (h.parent_session) wire::put_str(b, 2, *h.parent_session, true);
        if (h.forked_at) {
            wire::put_tag(b, 3, wire::WireType::varint);
            wire::put_varint(b, *h.forked_at);
        }
    });
    return bytes;
}

void encode_record(const core::Patch& patch, frame::Bytes& buf) {
    buf.clear();
    auto ok = frame::put(buf, [&](frame::Bytes& b) { proto::encode(patch, b); });
    if (!ok) raise(je::TooLarge{ok.error()});
}

RecordReader::RecordReader(const std::filesystem::path& p, std::uint64_t off, std::uint64_t e, std::uint64_t seq)
    : path(p), offset(off), end(e), next_seq(seq) {
    constexpr std::size_t cap = 64 * 1024;
    iobuf_ = std::make_unique<char[]>(cap);
    in_.rdbuf()->pubsetbuf(iobuf_.get(), cap);
    in_.open(path, std::ios::binary);
    if (!in_) raise_io(path);
    if (!in_.seekg(static_cast<std::streamoff>(offset))) raise_io(path, EIO);
}

frame::Frame RecordReader::read() {
    auto f = frame::read(in_, end - offset, buf_);
    if (!f) raise_io(path, f.error());
    return *f;
}

core::Patch RecordReader::accept(std::uint32_t len) {
    auto patch = proto::decode_patch(buf_);
    if (!patch) raise(corrupt(proto::to_string(patch.error())));
    if (patch->seq != next_seq) raise(corrupt(std::format("expected seq {}, found {}", next_seq, patch->seq)));
    offset += frame::header_len + len;
    ++next_seq;
    return std::move(*patch);
}

std::optional<core::Patch> RecordReader::next_patch() {
    if (offset >= end) return std::nullopt;
    const auto f = read();
    switch (f.kind) {
    case frame::Kind::whole: return accept(f.len);
    case frame::Kind::short_: raise(corrupt("record runs past the end"));
    case frame::Kind::bad_len: raise(corrupt(std::format("bad record length {}", f.len)));
    case frame::Kind::bad_crc: break;
    }
    raise(corrupt("checksum mismatch"));
}

core::Patch RecordReader::expect_patch(std::uint64_t target) {
    auto p = next_patch();
    if (!p) raise(corrupt(std::format("journal ends before seq {}", target)));
    return std::move(*p);
}

Recovered recover(const std::filesystem::path& dir) {
    const auto path = dir / JOURNAL_FILE;
    auto [h, data_start] = read_header(path);
    std::error_code ec;
    const std::uint64_t file_len = std::filesystem::file_size(path, ec);
    if (ec) raise_io(path, ec.value());
    std::vector<snapshot::Meta> snapshots;
    for (auto& meta : list_snapshots(dir)) {
        // A snapshot counts only when the record it says it follows is really
        // there and ends where the snapshot resumes.
        if (meta.prev_offset >= data_start && probe(path, meta.prev_offset, file_len) == std::pair{meta.seq, meta.offset})
            snapshots.push_back(std::move(meta));
    }
    const std::uint64_t start = snapshots.empty() ? data_start : snapshots.back().offset;
    const std::uint64_t next_seq = snapshots.empty() ? 1 : snapshots.back().seq + 1;
    auto s = scan(path, file_len, start, next_seq);
    std::map<std::uint64_t, std::uint64_t> checkpoints{{1, data_start}};
    for (const auto& m : snapshots) checkpoints.insert_or_assign(m.seq + 1, m.offset);
    for (const auto& [seq, off] : s.checkpoints) checkpoints.insert_or_assign(seq, off);
    std::optional<Parent> parent;
    if (h.parent_session && h.forked_at) parent = Parent{std::move(*h.parent_session), *h.forked_at};
    else if (h.parent_session || h.forked_at) raise(je::CorruptHeader{path});
    auto last_record = s.last_record;
    if (!last_record && !snapshots.empty()) last_record = snapshots.back().prev_offset;
    return Recovered{std::move(h.session_id), std::move(parent), data_start, file_len, s.end, s.last_seq,
                     last_record, std::move(checkpoints), std::move(snapshots)};
}

} // namespace detail

} // namespace loa::bus
