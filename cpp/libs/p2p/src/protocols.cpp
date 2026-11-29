// Grant checks, the grant handshake, and the control, folder and app-added protocols.

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>

#include "loa/runtime/fs.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/time.hpp"
#include "wire.hpp"

namespace loa::p2p {
namespace stdfs = std::filesystem;
using runtime::time::now_ms;
using trust::Action;
using trust::Request;

namespace {

std::string text(const Bytes& b) { return {b.begin(), b.end()}; }
Bytes bytes(std::string_view s) { return {s.begin(), s.end()}; }

template <class A>
bool fill(A& out, std::string_view in) {
    if (in.size() != out.size()) return false;
    std::ranges::copy(in, out.begin());
    return true;
}

// Runs `work` on its own thread for up to `timeout`; a later result goes to `late`.
template <class T, class Work, class Late>
Result<T> with_timeout(std::chrono::milliseconds timeout, std::string what, Work work, Late late) {
    struct Shared {
        std::mutex mutex;
        std::condition_variable done;
        std::optional<Result<T>> result;
        bool abandoned = false;
    };
    auto shared = std::make_shared<Shared>();
    std::thread([shared, work = std::move(work), late = std::move(late)]() mutable {
        auto result = work();
        std::unique_lock lock(shared->mutex);
        if (shared->abandoned) return late(result);
        shared->result = std::move(result);
        shared->done.notify_all();
    }).detach();
    std::unique_lock lock(shared->mutex);
    if (!shared->done.wait_for(lock, timeout, [&] { return shared->result.has_value(); })) {
        shared->abandoned = true;
        return fail(Errc::timeout, what + " timed out");
    }
    return std::move(*shared->result);
}

} // namespace

// ---------------------------------------------------------------- grant checks

std::vector<trust::VerifiedGrant> GrantAccess::live(const NodeId& peer, std::int64_t now) const {
    std::vector<trust::VerifiedGrant> held;
    {
        std::scoped_lock lock(mutex_);
        if (auto it = held_.find(peer); it != held_.end()) held = it->second;
    }
    std::erase_if(held, [&](const trust::VerifiedGrant& g) {
        return g.expires_ms() <= now ||
               std::ranges::any_of(g.chain(), [&](const trust::Link& link) { return store_->is_revoked(link.grant); });
    });
    return held;
}

bool GrantAccess::allows(const NodeId& peer, const Request& request) const {
    const auto now = now_ms();
    return std::ranges::any_of(live(peer, now), [&](const auto& g) { return g.authorize(request, now).has_value(); });
}

void GrantAccess::set(const NodeId& peer, std::vector<trust::VerifiedGrant> grants) {
    std::scoped_lock lock(mutex_);
    held_.insert_or_assign(peer, std::move(grants));
}

std::vector<Action> GrantAccess::session_actions(const NodeId& peer, const trust::SessionFacts& facts) const {
    std::vector<Action> out;
    for (Action action : SESSION_ACTIONS)
        if (allows(peer, Request::session(action, facts))) out.push_back(action);
    return out;
}

bool GrantAccess::allows_in(const NodeId& peer, const core::Dom& dom, Action action, std::optional<core::NodeId> node) const {
    const auto facts = trust::SessionFacts::from_dom(dom);
    if (!facts) return false;
    const auto now = now_ms();
    const auto turn = node ? trust::turn_of(dom, *node) : std::nullopt;
    return std::ranges::any_of(live(peer, now), [&](const trust::VerifiedGrant& grant) {
        return grant.authorize(Request::session(action, *facts), now).has_value() ||
               (turn && grant.authorize(Request::turn(action, *facts, *turn), now).has_value());
    });
}

bool GrantAccess::covers(const NodeId& peer, const trust::Resource& resource, Action action) const {
    namespace r = trust::resource;
    if (std::holds_alternative<r::Sandbox>(resource)) return allows(peer, Request::sandbox(action));
    if (const auto* ssh = std::get_if<r::Ssh>(&resource)) return allows(peer, Request::ssh(action, ssh->host));
    if (const auto* surface = std::get_if<r::Surface>(&resource)) return allows(peer, Request::surface(action, surface->uri));
    if (const auto* folder = std::get_if<r::Folder>(&resource)) return allows(peer, Request::folder(action, folder->path));
    return false;
}

core::NodeId target(const core::Draft& draft) {
    return std::visit(
        [](const auto& d) -> core::NodeId {
            if constexpr (requires { d.parent; }) return d.parent;
            else return d.node;
        },
        draft.v);
}

std::expected<void, bus::Denied> GrantAccess::authorize(const bus::SessionId& session, const bus::NodeKey& requester,
                                                        const core::Draft& draft, const core::Dom& dom) const {
    if (allows_in(trust::from_bus(requester), dom, Action::drive, target(draft))) return {};
    return std::unexpected(bus::Denied{"no drive grant on " + session.str() + " for this peer"});
}

// ---------------------------------------------------------------- grant handshake

Result<> challenge(Parts& parts, const NodeId& peer, Stream& stream) {
    return guard([&] {
        const auto nonce = must(trust::Challenge::random());
        pb::Frame frame;
        frame.mutable_challenge()->set_nonce(std::string(nonce.bytes.begin(), nonce.bytes.end()));
        auto reply = must(wire::call<pb::Frame>(stream, frame));
        if (!reply.has_present()) raise(Errc::protocol, "expected the requester's grants");
        std::vector<trust::VerifiedGrant> proven;
        for (const auto& grant : reply.present().grants()) {
            trust::Proof proof;
            if (!fill(proof.bytes, grant.proof())) continue;
            const auto token = bytes(grant.token());
            auto verified = parts.grants->verify(token, proof, peer, nonce, now_ms());
            if (verified) proven.push_back(std::move(*verified));
            else runtime::log::debug("p2p", "grant from " + peer.to_string() + " refused: " + verified.error().msg);
        }
        parts.access->set(peer, std::move(proven));
    });
}

Result<> present(Parts& parts, const NodeId& peer, Stream& stream) {
    return guard([&] {
        auto frame = must(wire::expect<pb::Frame>(*stream.recv));
        trust::Challenge nonce;
        if (!frame.has_challenge() || !fill(nonce.bytes, frame.challenge().nonce()))
            raise(Errc::protocol, "expected a 32-byte challenge");
        pb::Frame out;
        for (auto& g : must(parts.grants->received_all())) {
            if (g.root != peer || g.refused_ms || g.expires_ms <= now_ms()) continue;
            const auto proof = trust::prove(parts.grants->identity(), nonce, g.token);
            auto* presented = out.mutable_present()->add_grants();
            presented->set_token(text(g.token));
            presented->set_proof(std::string(proof.bytes.begin(), proof.bytes.end()));
        }
        out.mutable_present();
        must(wire::send(*stream.send, out));
    });
}

// ---------------------------------------------------------------- control

namespace {

// Exchanges hellos on `stream`; the peer's is recorded.
void hello(Parts& parts, const Connection& conn, Stream& stream) {
    pb::ControlFrame mine;
    auto* h = mine.mutable_hello();
    h->set_app_version(parts.config.app_version);
    h->set_name(parts.config.name);
    for (const auto label : wire::LOCAL) {
        auto* p = h->add_protocols();
        p->set_name(std::string(label.substr(0, label.rfind('/'))));
        p->set_version(static_cast<std::uint32_t>(std::stoul(std::string(label.substr(label.rfind('/') + 1)))));
    }
    const auto answer = must(wire::call<pb::ControlFrame>(stream, mine));
    if (!answer.has_hello()) raise(Errc::protocol, "first control frame must be hello");
    const auto& peer = answer.hello();
    std::vector<std::string> labels;
    for (const auto& p : peer.protocols()) {
        if (p.name().empty() || p.version() == 0) raise(Errc::protocol, "invalid peer hello");
        labels.push_back(std::format("{}/{}", p.name(), p.version()));
    }
    if (peer.app_version().empty()) raise(Errc::protocol, "invalid peer hello");
    parts.peers->observe(conn->remote(), peer.app_version(), peer.name(), std::move(labels), conn->kind());
    parts.changed();
}

pb::ControlFrame request_frame(ControlKind kind, const Bytes& payload) {
    pb::ControlFrame frame;
    switch (kind) {
        case ControlKind::presence: {
            auto* p = frame.mutable_presence();
            p->set_online(true);
            p->set_last_seen_ms(now_ms());
            break;
        }
        case ControlKind::deliver: frame.mutable_delivery()->set_token(text(payload)); break;
        case ControlKind::renew: frame.mutable_renewal()->set_grant_id(text(payload)); break;
        case ControlKind::revoke: frame.mutable_revocation()->set_grant_id(text(payload)); break;
    }
    return frame;
}

// The owner's answer to one control request.
pb::ControlFrame answer(Parts& parts, const NodeId& peer, const pb::ControlFrame& request) {
    if (request.has_renewal()) {
        pb::ControlFrame out;
        auto* result = out.mutable_renewal_result();
        if (auto issued = parts.grants->renew(trust::GrantId{request.renewal().grant_id()}, peer, now_ms()))
            result->set_token(text(issued->token));
        else result->set_refusal(issued.error().msg);
        return out;
    }
    auto handled = guard([&] {
        if (request.has_delivery()) {
            trust::PublicKey root = peer;
            if (!request.delivery().root().empty() && !fill(root.bytes, request.delivery().root()))
                raise(Errc::protocol, "root key is not 32 bytes");
            if (must(parts.grants->receive(root, bytes(request.delivery().token()))).issuer != peer)
                raise(Errc::rejected, "only a grant's issuer may deliver it");
        } else if (request.has_revocation()) {
            const trust::GrantId id{request.revocation().grant_id()};
            const auto held = must(parts.grants->received(id));
            if (!held) return;
            if (held->issuer != peer) raise(Errc::rejected, "only a grant's issuer may revoke it");
            must(parts.grants->record_revocation(id, held->issuer, now_ms()));
            must(parts.grants->mark_refused(id, now_ms()));
        } else if (!request.has_presence()) {
            raise(Errc::protocol, "not a request");
        }
    });
    if (handled) parts.changed();
    return wire::ack<pb::ControlFrame>(handled ? std::nullopt : std::optional(handled.error().msg));
}

Result<> serve_control(Parts& parts, const Connection& conn, Stream stream) {
    return guard([&] {
        hello(parts, conn, stream);
        const auto request = must(wire::recv<pb::ControlFrame>(*stream.recv));
        if (!request) return;
        must(wire::send(*stream.send, answer(parts, conn->remote(), *request)));
        must(stream.send->shutdown());
    });
}

} // namespace

Result<Bytes> control_call_on(Parts& parts, const Connection& conn, ControlKind kind, Bytes payload) {
    return guard([&] {
        auto stream = must(conn->open_stream());
        hello(parts, conn, stream);
        const auto answer = must(wire::call<pb::ControlFrame>(stream, request_frame(kind, payload)));
        if (kind != ControlKind::renew) return Bytes{};
        if (!answer.has_renewal_result()) raise(Errc::protocol, "unexpected answer");
        if (!answer.renewal_result().has_token()) raise(Errc::rejected, answer.renewal_result().refusal());
        return bytes(answer.renewal_result().token());
    });
}

Result<Bytes> control_call(Parts& parts, const NodeId& peer, ControlKind kind, Bytes payload) {
    auto conn = parts.dial(peer, wire::CONTROL);
    if (!conn) return std::unexpected(conn.error());
    auto answer = with_timeout<Bytes>(
        CALL_TIMEOUT, "the control request",
        [&parts, conn = *conn, kind, payload = std::move(payload)] { return control_call_on(parts, conn, kind, payload); },
        [](Result<Bytes>&) {});
    (*conn)->close(0, "done");
    return answer;
}

NodeProbe prober(std::weak_ptr<Parts> weak) {
    return [weak](const SocketAddr& address) -> std::optional<NodeId> {
        auto parts = weak.lock();
        if (!parts) return std::nullopt;
        auto proven = with_timeout<NodeId>(
            std::chrono::seconds(6), "probing " + address,
            [parts, address]() -> Result<NodeId> {
                auto conn = parts->dial_any(address, wire::CONTROL);
                if (!conn) return std::unexpected(conn.error());
                auto answered = control_call_on(*parts, *conn, ControlKind::presence);
                (*conn)->close(0, "done");
                if (!answered) return std::unexpected(answered.error());
                return (*conn)->remote();
            },
            [](Result<NodeId>&) {});
        return proven ? std::optional(*proven) : std::nullopt;
    };
}

Result<Connection> Parts::dial(const NodeId& peer, std::string_view alpn) {
    std::shared_ptr<Net> current;
    {
        std::scoped_lock lock(mutex);
        current = net;
    }
    if (!current) return fail(Errc::closed, "the peer endpoint is not running");
    return with_timeout<Connection>(
        CALL_TIMEOUT, "dialing the peer",
        [current, peer, hints = peers->hints(peer), alpn = std::string(alpn)] { return current->dial(peer, hints, alpn); },
        [](Result<Connection>& late) {
            if (late) (*late)->close(0, "timed out");
        });
}

Result<Connection> Parts::dial_any(const SocketAddr& addr, std::string_view alpn) {
    std::shared_ptr<Net> current;
    {
        std::scoped_lock lock(mutex);
        current = net;
    }
    if (!current) return fail(Errc::closed, "the peer endpoint is not running");
    return current->dial_any(addr, alpn);
}

// ---------------------------------------------------------------- folders

namespace {

constexpr std::size_t CHUNK = 512 * 1024; // file bytes per frame, well under the frame limit

// A refusal sent to the requester as the reply's error.
struct Refusal {
    std::string text;
};
[[noreturn]] void refuse(std::string text) { throw Refusal{std::move(text)}; }

std::string io_text(const std::error_code& ec) { return std::format("{} (os error {})", ec.message(), ec.value()); }
std::string too_big(std::string_view verb) {
    return std::format("files over {} MiB can't be {} over the peer link", MAX_FOLDER_FILE >> 20, verb);
}

pb::FolderReply done() {
    pb::FolderReply reply;
    reply.set_done(true);
    return reply;
}

// The path a request names, checked against the grants (`covered`) and the shared folder.
stdfs::path resolve_in(const std::function<bool(std::string_view)>& covered, bool write, const std::string& folder,
                       const std::string& path) {
    if (!covered(folder)) refuse(std::format("no grant lets this node {} {}", write ? "write to" : "read", folder));
    auto root = runtime::fs::canonicalize(folder);
    if (!root) refuse(std::format("{} can't be opened: {}", folder, root.error().msg));
    if (!covered(root->string())) refuse(std::format("{} leads outside the shared folder", folder));
    std::error_code ec;
    if (write) {
        const auto status = stdfs::symlink_status(*root / path, ec);
        if (!ec && stdfs::is_symlink(status)) refuse(std::format("{} is a symlink", path));
        if (ec && ec != std::errc::no_such_file_or_directory) refuse(std::format("{}: {}", path, io_text(ec)));
    }
    auto target = runtime::fs::confine(*root, path);
    if (!target && target.error().code == Errc::permission_denied) refuse(std::format("{} is outside the shared folder", path));
    if (!target) refuse(std::format("{}: {}", path, target.error().msg));
    const auto status = stdfs::status(*target, ec);
    if (write && *target == *root) refuse("name a file to write");
    if (write && !ec && stdfs::is_directory(status)) refuse(std::format("{} is a folder", path));
    if (!write && (ec || !stdfs::exists(status)))
        refuse(std::format("{}: {}", path, io_text(ec ? ec : std::make_error_code(std::errc::no_such_file_or_directory))));
    return *target;
}

pb::FolderReply list_dir(const stdfs::path& dir) {
    std::error_code ec;
    stdfs::directory_iterator it(dir, ec);
    if (ec) refuse(io_text(ec));
    std::vector<FolderEntry> entries;
    for (const auto& entry : it) {
        auto status = stdfs::status(entry.path(), ec);
        if (ec) status = stdfs::symlink_status(entry.path(), ec);
        if (ec) refuse(io_text(ec));
        const bool is_dir = stdfs::is_directory(status);
        const auto size = !is_dir && stdfs::is_regular_file(status) ? stdfs::file_size(entry.path(), ec) : 0;
        entries.push_back({entry.path().filename().string(), is_dir, ec ? 0 : size});
    }
    const auto lower = [](std::string s) {
        std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    std::ranges::sort(entries, [&](const FolderEntry& a, const FolderEntry& b) {
        return a.dir != b.dir ? a.dir : lower(a.name) < lower(b.name);
    });
    auto reply = done();
    for (const auto& e : entries) {
        auto* out = reply.add_entries();
        out->set_name(e.name);
        out->set_dir(e.dir);
        out->set_size(e.size);
    }
    return reply;
}

void send_file(SendHalf& tx, const stdfs::path& path) {
    std::error_code ec;
    if (!stdfs::is_regular_file(path, ec)) refuse(ec ? io_text(ec) : "not a file");
    if (stdfs::file_size(path, ec) > MAX_FOLDER_FILE) refuse(too_big("opened"));
    std::ifstream in(path, std::ios::binary);
    if (!in) refuse(io_text(std::error_code(errno, std::generic_category())));
    const std::string data(std::istreambuf_iterator<char>(in), {});
    if (data.empty()) must(wire::send(tx, done()));
    for (std::size_t at = 0; at < data.size(); at += CHUNK) {
        pb::FolderReply reply;
        reply.set_data(data.substr(at, CHUNK));
        reply.set_done(at + CHUNK >= data.size());
        must(wire::send(tx, reply));
    }
}

// Answers an accepted request; refusals go back as the reply's error.
void answer_folder(Parts& parts, const NodeId& peer, Stream& stream, const pb::FolderRequest& request) {
    auto& tx = *stream.send;
    const bool write = request.op() == "write";
    if (!write && request.op() != "list" && request.op() != "read") refuse("unknown folder request");
    if (write && request.size() > MAX_FOLDER_FILE) refuse(too_big("written"));
    const auto covered = [&](std::string_view path) {
        return parts.access->allows(peer, Request::folder(write ? Action::write : Action::read, path));
    };
    const auto target = resolve_in(covered, write, request.folder(), request.path());
    pb::FolderReply ready;
    ready.set_ready(true);
    must(wire::send(tx, ready));
    if (request.op() == "list") return must(wire::send(tx, list_dir(target)));
    if (!write) return send_file(tx, target);
    std::string data;
    while (data.size() < request.size()) {
        const auto chunk = must(wire::recv<pb::FolderRequest>(*stream.recv));
        if (!chunk || chunk->data().empty() || data.size() + chunk->data().size() > request.size())
            refuse("the file's bytes don't match its size");
        data += chunk->data();
    }
    if (auto written = runtime::fs::write_atomic(target, data); !written) refuse(written.error().msg);
    must(wire::send(tx, done()));
}

Result<> serve_folder(Parts& parts, const Connection& conn, Stream stream) {
    return guard([&] {
        const auto request = must(wire::recv<pb::FolderRequest>(*stream.recv));
        if (!request) raise(Errc::protocol, "no request");
        must(challenge(parts, conn->remote(), stream));
        try {
            answer_folder(parts, conn->remote(), stream, *request);
        } catch (Refusal& refusal) {
            pb::FolderReply reply;
            reply.set_error(refusal.text);
            reply.set_done(true);
            must(wire::send(*stream.send, reply));
        }
    });
}

// Sends the request and its upload, then feeds each answer to `on_reply` until it returns true.
Result<> folder_request(Parts& parts, const NodeId& peer, std::string_view op, std::string_view folder,
                        std::string_view path, std::span<const std::uint8_t> upload,
                        const std::function<bool(const pb::FolderReply&)>& on_reply) {
    auto conn = parts.dial(peer, wire::FOLDER);
    if (!conn) return std::unexpected(conn.error());
    auto result = guard([&] {
        auto stream = must((*conn)->open_stream());
        pb::FolderRequest request;
        request.set_op(std::string(op));
        request.set_folder(std::string(folder));
        request.set_path(std::string(path));
        request.set_size(upload.size());
        must(wire::send(*stream.send, request));
        must(present(parts, peer, stream));
        if (!must(wire::expect<pb::FolderReply>(*stream.recv)).ready()) raise(Errc::protocol, "expected the owner's go-ahead");
        for (std::size_t at = 0; at < upload.size(); at += CHUNK) {
            const auto part = upload.subspan(at, std::min(CHUNK, upload.size() - at));
            pb::FolderRequest chunk;
            chunk.set_data(std::string(part.begin(), part.end()));
            must(wire::send(*stream.send, chunk));
        }
        while (!on_reply(must(wire::expect<pb::FolderReply>(*stream.recv)))) {
        }
    });
    (*conn)->close(0, "done");
    return result;
}

} // namespace

Result<std::vector<FolderEntry>> folder_list(Parts& parts, const NodeId& peer, std::string_view folder, std::string_view path) {
    std::vector<FolderEntry> out;
    auto r = folder_request(parts, peer, "list", folder, path, {}, [&](const pb::FolderReply& reply) {
        for (const auto& e : reply.entries()) out.push_back({e.name(), e.dir(), e.size()});
        return true;
    });
    if (!r) return std::unexpected(r.error());
    return out;
}

Result<Bytes> folder_read(Parts& parts, const NodeId& peer, std::string_view folder, std::string_view path) {
    Bytes data;
    auto r = folder_request(parts, peer, "read", folder, path, {}, [&](const pb::FolderReply& reply) {
        data.insert(data.end(), reply.data().begin(), reply.data().end());
        if (data.size() > MAX_FOLDER_FILE) raise(Errc::protocol, "the file is larger than the owner said");
        return reply.done();
    });
    if (!r) return std::unexpected(r.error());
    return data;
}

Result<> folder_write(Parts& parts, const NodeId& peer, std::string_view folder, std::string_view path,
                      std::span<const std::uint8_t> data) {
    if (data.size() > MAX_FOLDER_FILE) return fail(Errc::rejected, too_big("written"));
    return folder_request(parts, peer, "write", folder, path, data, [](const pb::FolderReply&) { return true; });
}

// ---------------------------------------------------------------- app-added protocols

namespace {

// Stream halves that keep their connection open.
class HeldSend final : public SendHalf {
  public:
    HeldSend(std::unique_ptr<SendHalf> half, Connection conn) : half_(std::move(half)), conn_(std::move(conn)) {}
    Result<> write_all(std::span<const std::uint8_t> data) override { return half_->write_all(data); }
    Result<> shutdown() override { return half_->shutdown(); }

  private:
    std::unique_ptr<SendHalf> half_;
    Connection conn_;
};

class HeldRecv final : public RecvHalf {
  public:
    HeldRecv(std::unique_ptr<RecvHalf> half, Connection conn) : half_(std::move(half)), conn_(std::move(conn)) {}
    Result<std::size_t> read(std::span<std::uint8_t> buf) override { return half_->read(buf); }

  private:
    std::unique_ptr<RecvHalf> half_;
    Connection conn_;
};

Result<> serve_added(Parts& parts, const Connection& conn, Stream stream, const AddedProtocol& protocol) {
    return guard([&] {
        const auto peer = conn->remote();
        must(wire::expect<pb::Frame>(*stream.recv));
        must(challenge(parts, peer, stream));
        const auto& [resource, action] = protocol.required;
        if (!parts.access->covers(peer, resource, action)) {
            const auto error = std::format("no grant for {} on this node", protocol.name);
            must(wire::send(*stream.send, wire::ack<pb::Frame>(error)));
            raise(Errc::rejected, error);
        }
        must(wire::send(*stream.send, wire::ack<pb::Frame>()));
        protocol.serve(peer, std::move(stream));
    });
}

} // namespace

Result<Stream> open_added(Parts& parts, const NodeId& peer, std::string_view label) {
    return guard([&] {
        auto conn = must(parts.dial(peer, label));
        auto stream = must(conn->open_stream());
        must(wire::send(*stream.send, wire::ack<pb::Frame>()));
        must(present(parts, peer, stream));
        must(wire::expect<pb::Frame>(*stream.recv));
        return Stream{std::make_unique<HeldSend>(std::move(stream.send), conn),
                      std::make_unique<HeldRecv>(std::move(stream.recv), conn)};
    });
}

std::vector<Protocol> protocols(const std::vector<AddedProtocol>& added) {
    std::vector<Protocol> rows{{std::string(wire::CONTROL), serve_control},
                               {std::string(wire::SESSION), serve_session},
                               {std::string(wire::FOLDER), serve_folder}};
    for (const auto& protocol : added)
        rows.push_back({protocol.label(), [protocol](Parts& parts, const Connection& conn, Stream stream) {
                            return serve_added(parts, conn, std::move(stream), protocol);
                        }});
    return rows;
}

} // namespace loa::p2p
