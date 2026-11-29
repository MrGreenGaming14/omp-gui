#include "sftp.hpp"

#include <algorithm>
#include <atomic>
#include <format>

#include "loa/remote/limits.hpp"
#include "loa/runtime/time.hpp"
#include "session.hpp"
#include "wire.hpp"

namespace loa::remote::detail {

namespace {

constexpr std::string_view POSIX_RENAME = "posix-rename@openssh.com";
// Bytes per READ / WRITE request; every SFTP server accepts 32 KiB.
constexpr std::uint32_t CHUNK = 32 * 1024;
constexpr int READ_SLICE_MS = 50;

enum : std::uint8_t {
    FXP_INIT = 1,
    FXP_VERSION = 2,
    FXP_OPEN = 3,
    FXP_CLOSE = 4,
    FXP_READ = 5,
    FXP_WRITE = 6,
    FXP_LSTAT = 7,
    FXP_FSTAT = 8,
    FXP_OPENDIR = 11,
    FXP_READDIR = 12,
    FXP_REMOVE = 13,
    FXP_REALPATH = 16,
    FXP_STAT = 17,
    FXP_RENAME = 18,
    FXP_STATUS = 101,
    FXP_HANDLE = 102,
    FXP_DATA = 103,
    FXP_NAME = 104,
    FXP_ATTRS = 105,
    FXP_EXTENDED = 200,
};

enum : std::uint32_t { FX_OK = 0, FX_EOF = 1, FX_NO_SUCH_FILE = 2, FX_FAILURE = 4, FX_OP_UNSUPPORTED = 8 };
enum : std::uint32_t { READ = 0x01, WRITE = 0x02, CREATE = 0x08, TRUNCATE = 0x10, EXCLUDE = 0x20 };
enum : std::uint32_t { ATTR_SIZE = 0x1, ATTR_UIDGID = 0x2, ATTR_PERMISSIONS = 0x4, ATTR_ACMODTIME = 0x8, ATTR_EXTENDED = 0x80000000 };

// russh-sftp's `StatusCode` `Display` text.
std::string status_name(std::uint32_t code) {
    static constexpr std::string_view NAMES[] = {"Ok",           "Eof",           "No such file",    "Permission denied",    "Failure",
                                                 "Bad message",  "No connection", "Connection lost", "Operation unsupported"};
    return code < std::size(NAMES) ? std::string(NAMES[code]) : "status " + std::to_string(code);
}

std::optional<FileAttributes> read_attrs(wire::Reader& r) {
    const auto flags = r.u32();
    if (!flags) return std::nullopt;
    FileAttributes a;
    bool ok = true;
    const auto take = [&](auto& field, auto value) { ok = ok && value; field = value; };
    if (*flags & ATTR_SIZE) take(a.size, r.u64());
    if (*flags & ATTR_UIDGID) take(a.uid, r.u32()), take(a.gid, r.u32());
    if (*flags & ATTR_PERMISSIONS) take(a.permissions, r.u32());
    if (*flags & ATTR_ACMODTIME) take(a.atime, r.u32()), take(a.mtime, r.u32());
    if (!ok) return std::nullopt;
    if (*flags & ATTR_EXTENDED) {
        const auto count = r.u32();
        if (!count) return std::nullopt;
        for (std::uint32_t i = 0; i < *count; ++i) {
            if (!r.string() || !r.string()) return std::nullopt;
        }
    }
    return a;
}

// Strings followed by optional u32/u64 fields, the SFTP request bodies.
template <typename... T>
std::string body(const T&... fields) {
    wire::Bytes b;
    const auto put = [&](const auto& f) {
        using F = std::decay_t<decltype(f)>;
        if constexpr (std::is_same_v<F, std::uint32_t>) wire::put_u32(b, f);
        else if constexpr (std::is_same_v<F, std::uint64_t>) wire::put_u64(b, f);
        else wire::put_string(b, f);
    };
    (put(fields), ...);
    return b;
}

// OPEN `path` with `flags`, setting only the permission bits.
std::string open_body(std::string_view path, std::uint32_t flags, std::optional<std::uint32_t> permissions) {
    auto b = body(path, flags, permissions ? std::uint32_t{ATTR_PERMISSIONS} : std::uint32_t{0});
    if (permissions) wire::put_u32(b, *permissions);
    return b;
}

std::string temp_name(const std::string& path) {
    static std::atomic<std::uint64_t> counter{0};
    const auto [dir, name] = split(path);
    return std::format("{}{}.{}.loa-{:x}-{}.tmp", dir, dir == "/" ? "" : "/", name, loa::runtime::time::now_us(), counter.fetch_add(1));
}

} // namespace

// A reply: its type, and either a status code or the body after the request id.
struct Sftp::Reply {
    std::uint8_t type = 0;
    std::uint32_t status = FX_OK;
    std::string body;
};

Result<std::shared_ptr<Sftp>> Sftp::open(std::shared_ptr<Link> link, const std::string& host) {
    auto channel = open_channel(*link, host);
    if (!channel) return std::unexpected(channel.error());
    {
        std::lock_guard lock(link->mu);
        if (ssh_channel_request_subsystem(*channel, "sftp") != SSH_OK) {
            auto e = Error::ssh(host, ssh_get_error(link->ssh));
            ssh_channel_free(*channel);
            return std::unexpected(std::move(e));
        }
    }
    std::shared_ptr<Sftp> sftp(new Sftp(link, *channel, host));
    wire::Bytes init;
    wire::put_u32(init, 5);
    wire::put_u8(init, FXP_INIT);
    wire::put_u32(init, 3);
    std::lock_guard guard(sftp->mu_);
    auto packet = sftp->exchange(init);
    if (!packet) return std::unexpected(packet.error());
    wire::Reader r(*packet);
    if (r.u8() != FXP_VERSION || !r.u32()) return std::unexpected(Error::sftp(host, "Unexpected packet"));
    while (!r.empty()) {
        const auto name = r.string();
        const auto data = r.string();
        if (!name || !data) break;
        if (*name == POSIX_RENAME && *data == "1") sftp->posix_rename_ = true;
    }
    return sftp;
}

Sftp::~Sftp() { close_channel(*link_, channel_); }

Result<std::string> Sftp::exchange(const std::string& packet) {
    const auto io_error = [&] { return std::unexpected(Error::sftp(host_, std::string("I/O: ") + ssh_get_error(link_->ssh))); };
    {
        std::lock_guard lock(link_->mu);
        if (ssh_channel_write(channel_, packet.data(), static_cast<std::uint32_t>(packet.size())) == SSH_ERROR) return io_error();
    }
    char buf[CHUNK + 1024];
    for (;;) {
        if (inbox_.size() >= 4) {
            const auto len = *wire::Reader(std::string_view(inbox_).substr(0, 4)).u32();
            if (inbox_.size() >= 4 + static_cast<std::size_t>(len)) {
                auto reply = inbox_.substr(4, len);
                inbox_.erase(0, 4 + static_cast<std::size_t>(len));
                return reply;
            }
        }
        std::lock_guard lock(link_->mu);
        const int n = ssh_channel_read_timeout(channel_, buf, sizeof buf, 0, READ_SLICE_MS);
        if (n == SSH_ERROR) return io_error();
        if (n > 0) {
            inbox_.append(buf, static_cast<std::size_t>(n));
        } else if (ssh_channel_is_eof(channel_) || ssh_channel_is_closed(channel_)) {
            return std::unexpected(Error::sftp(host_, "I/O: the SFTP channel closed"));
        }
    }
}

Result<Sftp::Reply> Sftp::call(std::uint8_t type, const std::string& body, std::string_view what, std::string_view path, std::uint8_t want,
                               std::initializer_list<std::uint32_t> pass) {
    const auto fail = [&](std::string_view why) { return std::unexpected(Error::sftp(host_, std::format("{} {}: {}", what, path, why))); };
    Reply reply;
    {
        std::lock_guard guard(mu_);
        const auto id = ++next_id_;
        wire::Bytes packet;
        wire::put_u32(packet, static_cast<std::uint32_t>(1 + 4 + body.size()));
        wire::put_u8(packet, type);
        wire::put_u32(packet, id);
        auto got = exchange(packet + body);
        if (!got) return fail(got.error().reason());
        wire::Reader r(*got);
        const auto reply_type = r.u8();
        if (!reply_type || r.u32() != id) return fail("Unexpected packet");
        reply = Reply{*reply_type, FX_OK, std::string(r.rest())};
    }
    if (reply.type == FXP_STATUS) {
        reply.status = wire::Reader(reply.body).u32().value_or(FX_FAILURE);
        if ((want == FXP_STATUS && reply.status == FX_OK) || std::ranges::find(pass, reply.status) != pass.end()) return reply;
        return std::unexpected(Error::sftp(host_, std::format("status: {} {}: {}", what, path, status_name(reply.status))));
    }
    if (reply.type != want) return fail("Unexpected packet");
    return reply;
}

Result<std::string> Sftp::call_string(std::uint8_t type, const std::string& body, std::string_view what, std::string_view path,
                                      std::uint8_t want) {
    auto reply = call(type, body, what, path, want);
    if (!reply) return std::unexpected(reply.error());
    wire::Reader r(reply->body);
    if (const auto s = r.string()) return std::string(*s);
    return std::unexpected(Error::sftp(host_, std::format("{} {}: Unexpected packet", what, path)));
}

Result<std::string> Sftp::realpath(const std::string& path) {
    auto reply = call(FXP_REALPATH, body(path), "realpath", path, FXP_NAME);
    if (!reply) return std::unexpected(reply.error());
    wire::Reader r(reply->body);
    const auto count = r.u32();
    const auto name = r.string();
    if (!count || *count == 0 || !name) return std::unexpected(Error::sftp(host_, "realpath " + path + ": empty reply"));
    return std::string(*name);
}

Result<std::optional<FileAttributes>> Sftp::stat(const std::string& path, bool follow) {
    auto reply = call(follow ? FXP_STAT : FXP_LSTAT, body(path), "stat", path, FXP_ATTRS, {FX_NO_SUCH_FILE});
    if (!reply) return std::unexpected(reply.error());
    if (reply->type == FXP_STATUS) return std::optional<FileAttributes>{};
    wire::Reader r(reply->body);
    if (auto attrs = read_attrs(r)) return attrs;
    return std::unexpected(Error::sftp(host_, "stat " + path + ": Unexpected packet"));
}

Result<std::string> Sftp::read(const std::string& path, std::uint64_t max) {
    auto handle = call_string(FXP_OPEN, open_body(path, READ, std::nullopt), "open", path, FXP_HANDLE);
    if (!handle) return std::unexpected(handle.error());
    const auto handle_body = body(*handle);
    auto result = [&]() -> Result<std::string> {
        auto st = call(FXP_FSTAT, handle_body, "fstat", path, FXP_ATTRS);
        if (!st) return std::unexpected(st.error());
        wire::Reader ar(st->body);
        const auto attrs = read_attrs(ar);
        if (!attrs) return std::unexpected(Error::sftp(host_, "fstat " + path + ": Unexpected packet"));
        if (attrs->size && *attrs->size > max) return std::unexpected(Error::too_large(path, *attrs->size, max));
        std::string out;
        if (attrs->size) out.reserve(static_cast<std::size_t>(*attrs->size));
        for (;;) {
            auto data = call(FXP_READ, handle_body + body(std::uint64_t{out.size()}, CHUNK), "read", path, FXP_DATA, {FX_EOF});
            if (!data) return std::unexpected(data.error());
            if (data->type == FXP_STATUS) break;
            wire::Reader dr(data->body);
            const auto bytes = dr.string();
            if (!bytes) return std::unexpected(Error::sftp(host_, "read " + path + ": Unexpected packet"));
            if (bytes->empty()) break;
            out.append(*bytes);
            if (out.size() > max) return std::unexpected(Error::too_large(path, out.size(), max));
        }
        return out;
    }();
    (void)call(FXP_CLOSE, handle_body, "close", path, FXP_STATUS);
    return result;
}

Result<std::vector<std::pair<std::string, FileAttributes>>> Sftp::list(const std::string& path) {
    auto handle = call_string(FXP_OPENDIR, body(path), "opendir", path, FXP_HANDLE);
    if (!handle) return std::unexpected(handle.error());
    const auto handle_body = body(*handle);
    std::vector<std::pair<std::string, FileAttributes>> out;
    auto result = [&]() -> Result<void> {
        const auto bad = [&] { return std::unexpected(Error::sftp(host_, "readdir " + path + ": Unexpected packet")); };
        for (;;) {
            auto names = call(FXP_READDIR, handle_body, "readdir", path, FXP_NAME, {FX_EOF});
            if (!names) return std::unexpected(names.error());
            if (names->type == FXP_STATUS) return {};
            wire::Reader r(names->body);
            const auto count = r.u32();
            if (!count) return bad();
            for (std::uint32_t i = 0; i < *count; ++i) {
                const auto name = r.string();
                const auto longname = r.string();
                auto attrs = name && longname ? read_attrs(r) : std::nullopt;
                if (!attrs) return bad();
                if (*name != "." && *name != "..") out.emplace_back(std::string(*name), *attrs);
            }
        }
    }();
    (void)call(FXP_CLOSE, handle_body, "close", path, FXP_STATUS);
    if (!result) return std::unexpected(result.error());
    std::ranges::sort(out, {}, &std::pair<std::string, FileAttributes>::first);
    return out;
}

Result<WriteMode> Sftp::write(const std::string& path, std::string_view data) {
    auto existing = stat(path, false);
    if (!existing) return std::unexpected(existing.error());
    std::optional<std::uint32_t> permissions;
    if (*existing && (*existing)->permissions) permissions = *(*existing)->permissions & 07777;

    // Writes `data` through a new handle on `target` and closes it.
    const auto write_file = [&](const std::string& handle, const std::string& target) -> Result<void> {
        Result<void> written;
        for (std::size_t offset = 0; offset < data.size() && written; offset += CHUNK) {
            auto reply = call(FXP_WRITE, body(handle, std::uint64_t{offset}, data.substr(offset, CHUNK)), "write", target, FXP_STATUS);
            if (!reply) written = std::unexpected(reply.error());
        }
        auto closed = call(FXP_CLOSE, body(handle), "close", target, FXP_STATUS);
        if (!written) return written;
        if (!closed) return std::unexpected(closed.error());
        return {};
    };

    const auto tmp = temp_name(path);
    auto handle = call_string(FXP_OPEN, open_body(tmp, WRITE | CREATE | EXCLUDE, permissions), "open", tmp, FXP_HANDLE);
    if (handle) {
        Result<Reply> renamed = write_file(*handle, tmp).and_then([&]() {
            // A plain SFTPv3 rename won't replace an existing file: Failure / Unsupported.
            return posix_rename_ ? call(FXP_EXTENDED, body(POSIX_RENAME, tmp, path), "rename", path, FXP_STATUS, {FX_FAILURE, FX_OP_UNSUPPORTED})
                                 : call(FXP_RENAME, body(tmp, path), "rename", path, FXP_STATUS, {FX_FAILURE, FX_OP_UNSUPPORTED});
        });
        if (renamed && renamed->status == FX_OK) return WriteMode::atomic;
        (void)call(FXP_REMOVE, body(tmp), "remove", tmp, FXP_STATUS);
        if (!renamed) return std::unexpected(renamed.error());
    } else if (!is_server_status(handle.error())) {
        return std::unexpected(handle.error());
    }
    auto target = call_string(FXP_OPEN, open_body(path, WRITE | CREATE | TRUNCATE, permissions), "open", path, FXP_HANDLE);
    if (!target) return std::unexpected(target.error());
    if (auto ok = write_file(*target, path); !ok) return std::unexpected(ok.error());
    return WriteMode::in_place;
}

} // namespace loa::remote::detail
