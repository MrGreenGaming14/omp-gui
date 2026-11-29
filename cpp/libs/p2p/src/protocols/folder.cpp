#include "loa/p2p/protocols/folder.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <system_error>

#include "loa/p2p/auth.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/time.hpp"

namespace loa::p2p::folder {

namespace {

namespace stdfs = std::filesystem;
using trust::Action;

// A refusal sent to the requester as the reply's error.
struct Refusal {
    std::string text;
};
[[noreturn]] void refuse(std::string text) { throw Refusal{std::move(text)}; }

std::string io_text(const std::error_code& ec) { return std::format("{} (os error {})", ec.message(), ec.value()); }

std::string too_big(std::string_view verb) {
    return std::format("files over {} MiB can't be {} over the peer link", MAX_FILE >> 20, verb);
}

wire::FolderReply done(std::vector<wire::WireEntry> entries = {}) {
    return wire::FolderReply{.entries = std::move(entries), .done = true};
}

// The path a request names, checked against the grants (`covered`) and the shared folder.
stdfs::path resolve(const std::function<bool(std::string_view)>& covered, bool write, const std::string& folder,
                    const std::string& path) {
    if (!covered(folder)) refuse(std::format("no grant lets this node {} {}", write ? "write to" : "read", folder));
    auto root = runtime::fs::canonicalize(folder);
    if (!root) refuse(std::format("{} can't be opened: {}", folder, root.error().message()));
    if (!covered(root->string())) refuse(std::format("{} leads outside the shared folder", folder));
    std::error_code ec;
    if (write) {
        auto status = stdfs::symlink_status(*root / path, ec);
        if (!ec && stdfs::is_symlink(status)) refuse(std::format("{} is a symlink", path));
        if (ec && ec != std::errc::no_such_file_or_directory) refuse(std::format("{}: {}", path, io_text(ec)));
    }
    auto target = runtime::fs::confine(*root, path);
    if (!target) {
        if (target.error().code() == ErrorCode::permission_denied) refuse(std::format("{} is outside the shared folder", path));
        refuse(std::format("{}: {}", path, target.error().message()));
    }
    auto status = stdfs::status(*target, ec);
    if (write && *target == *root) refuse("name a file to write");
    if (write && !ec && stdfs::is_directory(status)) refuse(std::format("{} is a folder", path));
    if (!write && (ec || !stdfs::exists(status)))
        refuse(std::format("{}: {}", path, io_text(ec ? ec : std::make_error_code(std::errc::no_such_file_or_directory))));
    return *target;
}

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::vector<wire::WireEntry> list(const stdfs::path& dir) {
    std::error_code ec;
    stdfs::directory_iterator it(dir, ec);
    if (ec) refuse(io_text(ec));
    std::vector<wire::WireEntry> entries;
    for (const auto& entry : it) {
        auto status = stdfs::status(entry.path(), ec);
        if (ec) status = stdfs::symlink_status(entry.path(), ec);
        if (ec) refuse(io_text(ec));
        const bool is_dir = stdfs::is_directory(status);
        std::uint64_t size = 0;
        if (!is_dir && stdfs::is_regular_file(status)) {
            size = stdfs::file_size(entry.path(), ec);
            if (ec) size = 0;
        }
        entries.push_back({entry.path().filename().string(), is_dir, size});
    }
    std::ranges::sort(entries, [](const wire::WireEntry& a, const wire::WireEntry& b) {
        if (a.dir != b.dir) return a.dir;
        return lower(a.name) < lower(b.name);
    });
    return entries;
}

Bytes read(const stdfs::path& path) {
    std::error_code ec;
    auto status = stdfs::status(path, ec);
    if (ec) refuse(io_text(ec));
    if (!stdfs::is_regular_file(status)) refuse("not a file");
    auto size = stdfs::file_size(path, ec);
    if (ec) refuse(io_text(ec));
    if (size > MAX_FILE) refuse(too_big("opened"));
    std::ifstream in(path, std::ios::binary);
    if (!in) refuse(io_text(std::error_code(errno, std::generic_category())));
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

// Sends the request and its upload, then feeds each answer to `on_reply` until it returns true.
Result<> request(NodeHost& host, const NodeId& peer, std::string_view op, std::string_view folder, std::string_view path,
                 std::span<const std::uint8_t> upload, const std::function<bool(wire::FolderReply)>& on_reply) {
    auto conn = host.dial(peer, wire::FOLDER);
    if (!conn) return std::unexpected(conn.error());
    auto result = guard([&] {
        auto stream = must((*conn)->open_stream());
        must(wire::send(*stream.send, wire::FolderRequest{std::string(op), std::string(folder), std::string(path), upload.size(), {}}));
        must(host.grants().present(peer, stream));
        if (!must(wire::expect<wire::FolderReply>(*stream.recv)).ready) raise(NodeError::Kind::protocol, "expected the owner's go-ahead");
        for (std::size_t at = 0; at < upload.size(); at += CHUNK) {
            auto part = upload.subspan(at, std::min(CHUNK, upload.size() - at));
            must(wire::send(*stream.send, wire::FolderRequest{.data = Bytes(part.begin(), part.end())}));
        }
        while (!on_reply(must(wire::expect<wire::FolderReply>(*stream.recv)))) {
        }
    });
    (*conn)->close(0, "done");
    return result;
}

// Answers an accepted request; refusals go back as the reply's error.
void answer(NodeHost& host, const Connection& conn, Stream& stream, const wire::FolderRequest& request) {
    auto& tx = *stream.send;
    const auto peer = trust::to_bus(conn->remote());
    const bool write = request.op == "write";
    if (!write && request.op != "list" && request.op != "read") refuse("unknown folder request");
    if (write && request.size > MAX_FILE) refuse(too_big("written"));
    auto access = host.grants().access;
    auto covered = [&](std::string_view path) {
        return access->GrantGate::allows(peer, trust::Request::folder(write ? Action::write : Action::read, path),
                                         runtime::time::now_ms());
    };
    const auto target = resolve(covered, write, request.folder, request.path);
    must(wire::send(tx, wire::make_ack(std::type_identity<wire::FolderReply>{}, std::nullopt)));
    if (request.op == "list") {
        must(wire::send(tx, done(list(target))));
    } else if (!write) {
        const auto bytes = read(target);
        if (bytes.empty()) must(wire::send(tx, done()));
        for (std::size_t at = 0; at < bytes.size(); at += CHUNK) {
            const auto end = std::min(bytes.size(), at + CHUNK);
            must(wire::send(tx, wire::FolderReply{.data = Bytes(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                                                                bytes.begin() + static_cast<std::ptrdiff_t>(end)),
                                                  .done = end == bytes.size()}));
        }
    } else {
        const auto size = static_cast<std::size_t>(request.size);
        std::string bytes;
        bytes.reserve(size);
        while (bytes.size() < size) {
            auto chunk = must(wire::recv<wire::FolderRequest>(*stream.recv));
            const auto data = chunk ? std::move(chunk->data) : Bytes{};
            if (data.empty() || bytes.size() + data.size() > size) refuse("the file's bytes don't match its size");
            bytes.append(data.begin(), data.end());
        }
        auto written = runtime::fs::write_atomic(target, bytes, std::nullopt);
        if (!written) refuse(written.error().message());
        must(wire::send(tx, done()));
    }
}

} // namespace

Result<> serve(NodeHost& host, const Connection& conn, Stream stream) {
    return guard([&] {
        auto request = must(wire::recv<wire::FolderRequest>(*stream.recv));
        if (!request) raise(NodeError::Kind::protocol, "no request");
        must(host.grants().challenge(conn->remote(), stream));
        try {
            answer(host, conn, stream, *request);
        } catch (Refusal& refusal) {
            must(wire::send(*stream.send, wire::make_ack(std::type_identity<wire::FolderReply>{}, std::move(refusal.text))));
        }
    });
}

Result<std::vector<FolderEntry>> list_remote(NodeHost& host, const NodeId& peer, std::string_view folder,
                                             std::string_view path) {
    std::vector<FolderEntry> out;
    auto r = request(host, peer, "list", folder, path, {}, [&](wire::FolderReply reply) {
        for (auto& e : reply.entries) out.push_back({std::move(e.name), e.dir, e.size});
        return true;
    });
    if (!r) return std::unexpected(r.error());
    return out;
}

Result<Bytes> read_remote(NodeHost& host, const NodeId& peer, std::string_view folder, std::string_view path) {
    Bytes bytes;
    auto r = request(host, peer, "read", folder, path, {}, [&](wire::FolderReply reply) {
        bytes.insert(bytes.end(), reply.data.begin(), reply.data.end());
        if (bytes.size() > MAX_FILE) raise(NodeError::Kind::protocol, "the file is larger than the owner said");
        return reply.done;
    });
    if (!r) return std::unexpected(r.error());
    return bytes;
}

Result<> write_remote(NodeHost& host, const NodeId& peer, std::string_view folder, std::string_view path,
                      std::span<const std::uint8_t> bytes) {
    if (bytes.size() > MAX_FILE) return fail(NodeError::Kind::refused, too_big("written"));
    return request(host, peer, "write", folder, path, bytes, [](wire::FolderReply) { return true; });
}

} // namespace loa::p2p::folder
