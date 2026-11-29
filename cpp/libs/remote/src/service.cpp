// The service: host limits, approvals and host key prompts, audited `remote_bash` /
// `remote_file` / login shells, the tools over it and their loopback MCP server.

#include <asio.hpp>

#include <cstdlib>
#include <format>
#include <thread>

#include "internal.hpp"
#include "loa/core/dom.hpp"
#include "loa/mcp/toolkit.hpp"
#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/text.hpp"
#include "loa/runtime/text_utf8.hpp"

namespace loa::remote {

namespace json = runtime::json;

namespace {
constexpr std::string_view ACTION_NAMES[] = {"read", "write", "list", "edit", "command", "terminal"};
constexpr std::string_view OUTCOME_NAMES[] = {"ok", "error", "refused", "denied", "cancelled", "timed_out"};
} // namespace

std::string_view to_string(Action action) noexcept { return ACTION_NAMES[static_cast<std::size_t>(action)]; }
std::string_view to_string(Outcome outcome) noexcept { return OUTCOME_NAMES[static_cast<std::size_t>(outcome)]; }

std::optional<Approval> approval_from_answer(std::string_view answer) {
    if (answer == core::answer::ALLOW_ONCE) return Approval::allow_once;
    if (answer == core::answer::ALLOW_SESSION) return Approval::allow_session;
    if (answer == core::answer::DENY) return Approval::deny;
    return std::nullopt;
}

// ---- prompts ----

struct PromptQueue::Slot {
    bool done = false, trust = false;
    Approval approval = Approval::deny;
    std::optional<std::string> reason;
};

void PromptQueue::on_change(std::function<void()> sink) {
    std::lock_guard lock(mu_);
    sinks_.push_back(std::move(sink));
}

void PromptQueue::changed(std::unique_lock<std::mutex>& lock) {
    auto sinks = sinks_;
    lock.unlock();
    cv_.notify_all();
    for (const auto& sink : sinks) sink();
}

std::vector<PromptView> PromptQueue::pending() const {
    std::lock_guard lock(mu_);
    std::vector<PromptView> out;
    for (const auto& [id, entry] : pending_) out.push_back(PromptView{id, entry.first});
    return out;
}

bool PromptQueue::answer(std::uint64_t id, bool trust) {
    std::unique_lock lock(mu_);
    const auto it = pending_.find(id);
    if (it == pending_.end() || !std::holds_alternative<HostKeyPrompt>(it->second.first)) return false;
    *it->second.second = Slot{true, trust};
    pending_.erase(it);
    changed(lock);
    return true;
}

bool PromptQueue::answer(std::uint64_t id, Approval approval, std::optional<std::string> reason) {
    std::unique_lock lock(mu_);
    const auto it = pending_.find(id);
    if (it == pending_.end() || !std::holds_alternative<ApprovalRequest>(it->second.first)) return false;
    *it->second.second = Slot{true, false, approval, std::move(reason)};
    pending_.erase(it);
    changed(lock);
    return true;
}

void PromptQueue::deny_session(std::string_view session_id) {
    for (const auto& view : pending()) {
        if (const auto* r = std::get_if<ApprovalRequest>(&view.prompt); r && r->session_id == session_id)
            answer(view.id, Approval::deny, "the session ended");
    }
}

std::shared_ptr<PromptQueue::Slot> PromptQueue::ask(Prompt prompt, std::stop_token stop) {
    auto slot = std::make_shared<Slot>();
    std::unique_lock lock(mu_);
    const auto id = ++next_;
    pending_.emplace(id, std::pair{std::move(prompt), slot});
    changed(lock);
    lock.lock();
    cv_.wait(lock, stop, [&] { return slot->done; });
    if (slot->done) return slot;
    if (pending_.erase(id) > 0) changed(lock);
    return nullptr;
}

bool PromptQueue::decide(HostKeyPrompt prompt, std::stop_token stop) {
    const auto slot = ask(std::move(prompt), stop);
    return slot && slot->trust;
}

std::pair<Approval, std::optional<std::string>> PromptQueue::approve(ApprovalRequest request, std::stop_token stop) {
    const auto slot = ask(std::move(request), stop);
    if (!slot) return {Approval::deny, "no answer"};
    return {slot->approval, slot->reason};
}

// ---- results ----

json::Value ExecOutput::to_json() const {
    constexpr std::string_view ENDS[] = {"exited", "timed_out", "cancelled"};
    return json::Object{{"stdout", out},
                        {"stderr", err},
                        {"exit_status", exit_status ? json::Value(std::uint64_t{*exit_status}) : json::Value()},
                        {"exit_signal", exit_signal ? json::Value(*exit_signal) : json::Value()},
                        {"stdout_dropped", out_dropped},
                        {"stderr_dropped", err_dropped},
                        {"end", std::string(ENDS[static_cast<int>(end)])}};
}

json::Value FileOutput::to_json() const {
    json::Object o{{"op", op}, {"path", path}};
    if (op == "read") o.insert(o.end(), {{"encoding", encoding}, {"content", content}, {"size", bytes}});
    else if (op == "list") o.emplace_back("entries", entries);
    else o.insert(o.end(), {{"bytes", bytes}, {"mode", atomic ? "atomic" : "in_place"}});
    return o;
}

Result<std::string> apply_edit(std::string_view text, std::string_view old_text, std::string_view new_text) {
    if (old_text.empty()) return fail(Errc::invalid_argument, "edit needs a non-empty `old` string");
    const auto first = text.find(old_text);
    if (first == std::string_view::npos) return fail(Errc::invalid_argument, "`old` string not found");
    std::size_t count = 0;
    for (auto at = first; at != std::string_view::npos; at = text.find(old_text, at + old_text.size())) ++count;
    if (count > 1) return fail(Errc::invalid_argument, std::format("`old` string occurs {} times; it must be unique", count));
    return std::string(text.substr(0, first)).append(new_text).append(text.substr(first + old_text.size()));
}

ServiceConfig ServiceConfig::from_home(const fs::path& home) {
    ServiceConfig c;
#if defined(_WIN32)
    const char* data = std::getenv("ProgramData");
    const auto system = fs::path(data && *data ? data : R"(C:\ProgramData)") / "ssh" / "ssh_known_hosts";
    c.agent = fs::path(R"(\\.\pipe\openssh-ssh-agent)");
#else
    const fs::path system = "/etc/ssh/ssh_known_hosts";
#endif
    c.known_hosts = {home / ".ssh/known_hosts", home / ".ssh/known_hosts2", system};
    c.known_hosts_write = home / ".ssh/known_hosts";
    if (const char* sock = std::getenv("SSH_AUTH_SOCK"); sock && *sock) c.agent = fs::path(sock);
    return c;
}

// ---- service ----

namespace {

Outcome outcome_of(const Error& e) {
    switch (e.code) {
    case Errc::rejected: return Outcome::refused;
    case Errc::permission_denied: return Outcome::denied;
    case Errc::cancelled: return Outcome::cancelled;
    case Errc::timeout: return Outcome::timed_out;
    default: return Outcome::error;
    }
}

std::unexpected<Error> refused(std::string reason) { return fail(Errc::rejected, "refused by host limits: " + reason); }
std::unexpected<Error> cancelled() { return fail(Errc::cancelled, "cancelled"); }

std::pair<Outcome, std::string> summary(const ExecOutput& o) {
    const auto status = o.exit_status ? std::format("exit {}", *o.exit_status) : o.exit_signal ? "signal " + *o.exit_signal : "no exit status";
    const auto outcome = o.end == ExecOutput::End::exited ? Outcome::ok : o.end == ExecOutput::End::timed_out ? Outcome::timed_out : Outcome::cancelled;
    return {outcome, std::format("{}; stdout {} bytes, stderr {} bytes", status, o.out.size() + o.out_dropped, o.err.size() + o.err_dropped)};
}
std::pair<Outcome, std::string> summary(const FileOutput& o) {
    if (o.op == "list") return {Outcome::ok, std::format("{} entries", o.entries.size())};
    return {Outcome::ok, std::format("{} bytes{}", o.bytes, o.op == "read" ? "" : o.atomic ? ", atomic" : ", in place")};
}
std::pair<Outcome, std::string> summary(const std::shared_ptr<Shell>&) { return {Outcome::ok, "login shell"}; }

// Checks a path's limits, then its real path on the host against the (resolved) allowed
// prefixes, so a symlink cannot lead outside them. A missing file to create resolves its parent.
Result<std::string> real_target(const Host& host, detail::Conn& c, const std::string& path, bool creating, std::string& target) {
    std::string real;
    auto existing = creating ? detail::sftp_stat(c, path) : Result<std::optional<detail::Attrs>>(detail::Attrs{});
    if (!existing) return std::unexpected(existing.error());
    const auto slash = path.rfind('/');
    auto resolved = detail::sftp_realpath(c, *existing ? path : slash == 0 ? "/" : path.substr(0, slash));
    if (!resolved) return std::unexpected(resolved.error());
    if (!*existing) resolved = (resolved->ends_with('/') ? *resolved : *resolved + "/") + path.substr(slash + 1);
    auto normalized = normalize(*resolved);
    if (!normalized) return fail(Errc::protocol, "sftp on " + host.name + ": server returned an unusable real path: " + normalized.error().msg);
    real = *normalized;
    if (real != path) target = path + " -> " + real;
    std::vector<std::string> prefixes;
    for (const auto& allowed : host.limits.allowed_paths) {
        auto prefix = normalize(allowed);
        if (!prefix) continue;
        if (*prefix == "/") return real;
        auto p = detail::sftp_realpath(c, *prefix);
        if (!p && p.error().code == Errc::io) return std::unexpected(p.error());
        if (p) prefixes.push_back(normalize(*p).value_or(*prefix));
        prefixes.push_back(*prefix);
    }
    if (std::ranges::any_of(prefixes, [&](const std::string& p) { return within(real, p); })) return real;
    return refused(path + " resolves to " + real + ", outside the allowed paths");
}

// Lexical checks before a byte is sent: the action, then the normalized path.
Result<std::string> check(const HostLimits& l, Action action, const std::optional<std::string>& path) {
    const bool mutates = action != Action::read && action != Action::list;
    if (l.read_only && mutates) return refused(std::format("host is read only; {} refused", to_string(action)));
    if (action == Action::command && !l.commands) return refused("commands are not allowed on this host");
    if (!path) return std::string();
    auto n = normalize(*path);
    if (!n) return refused(n.error().msg);
    if (l.allowed_paths.empty()) return refused(*n + " refused: no paths are allowed on this host");
    for (const auto& p : l.allowed_paths) {
        if (auto prefix = normalize(p); prefix && within(*n, *prefix)) return n;
    }
    std::string joined;
    for (const auto& p : l.allowed_paths) joined += (joined.empty() ? "" : ", ") + p;
    return refused(*n + " is outside the allowed paths (" + joined + ")");
}

} // namespace

Service::Service(std::shared_ptr<Audit> audit, ServiceConfig config)
    : audit_(std::move(audit)), pool_(std::make_unique<Pool>(prompts_, std::move(config))) {}

Service::~Service() = default;

void Service::set_hosts(std::vector<Host> hosts) {
    std::lock_guard lock(mu_);
    hosts_.clear();
    for (auto& h : hosts) hosts_.insert_or_assign(h.name, std::move(h));
}

std::optional<Host> Service::host(const std::string& name) const {
    std::lock_guard lock(mu_);
    const auto it = hosts_.find(name);
    return it == hosts_.end() ? std::nullopt : std::optional(it->second);
}

void Service::disconnect(const std::string& host) { pool_->disconnect(host); }

void Service::end_session(std::string_view session_id) {
    std::lock_guard lock(mu_);
    std::erase_if(grants_, [&](const auto& g) { return std::get<0>(g) == session_id; });
}

template <typename T>
Result<T> Service::audited(std::string_view session, std::string_view host, Action action, std::string_view target, Result<T> result) {
    auto [outcome, detail] = result ? summary(*result) : std::pair{outcome_of(result.error()), result.error().msg};
    auto recorded = audit_->record(AuditRecord{0, std::chrono::system_clock::now(), std::string(host), std::string(session), action,
                                               std::string(target), outcome, std::move(detail)});
    if (!recorded) return fail(recorded.error().code, "audit log: " + recorded.error().msg);
    return result;
}

Result<> Service::approve(std::string_view session, const Host& host, Action action, std::string_view target, std::string detail,
                          std::stop_token stop) {
    const bool command = action == Action::command;
    if (command ? host.limits.auto_approve_commands : host.limits.auto_approve_writes) return {};
    auto key = std::tuple{std::string(session), host.name, command};
    {
        std::lock_guard lock(mu_);
        if (grants_.contains(key)) return {};
    }
    auto [answer, reason] = prompts_.approve({std::string(session), host.name, action, std::string(target), std::move(detail)}, stop);
    if (stop.stop_requested()) return cancelled();
    if (answer == Approval::deny) return fail(Errc::permission_denied, reason ? "denied by the user: " + *reason : "denied by the user");
    if (answer == Approval::allow_session) {
        std::lock_guard lock(mu_);
        grants_.insert(std::move(key));
    }
    return {};
}

Result<ExecOutput> Service::bash(std::string_view session, const std::string& host_name, const std::string& command, std::optional<std::string> cwd,
                                 std::optional<std::uint64_t> timeout_secs, std::stop_token stop) {
    const auto full = cwd ? "cd " + runtime::exec::shell_quote(*cwd) + " && " + command : command;
    auto result = [&]() -> Result<ExecOutput> {
        const auto host = this->host(host_name);
        if (!host) return fail(Errc::rejected, "host `" + host_name + "` is not configured");
        const auto& l = host->limits;
        if (auto ok = check(l, Action::command, cwd); !ok) return std::unexpected(ok.error());
        if (command.find_first_not_of(" \t\r\n") == std::string::npos) return fail(Errc::invalid_argument, "command is empty");
        const auto secs = std::max<std::uint64_t>(std::min(timeout_secs.value_or(l.default_timeout_secs), l.max_timeout_secs), 1);
        if (stop.stop_requested()) return cancelled();
        if (auto ok = approve(session, *host, Action::command, command, (cwd ? "in " + *cwd + ", " : "") + std::format("timeout {}s", secs), stop); !ok)
            return std::unexpected(ok.error());
        auto conn = pool_->get(*host, stop);
        if (stop.stop_requested()) return cancelled();
        if (!conn) return std::unexpected(conn.error());
        std::string ignored;
        if (cwd) {
            if (auto real = real_target(*host, **conn, *cwd, false, ignored); !real) return std::unexpected(real.error());
        }
        return detail::exec(**conn, full, l.max_output_bytes, std::chrono::seconds(secs), stop);
    }();
    return audited(session, host_name, Action::command, full, std::move(result));
}

Result<std::shared_ptr<Shell>> Service::open_shell(const std::string& host_name, std::uint16_t cols, std::uint16_t rows) {
    auto result = [&]() -> Result<std::shared_ptr<Shell>> {
        const auto host = this->host(host_name);
        if (!host) return fail(Errc::rejected, "host `" + host_name + "` is not configured");
        auto conn = pool_->get(*host, {});
        if (!conn) return std::unexpected(conn.error());
        return detail::shell(*conn, cols, rows);
    }();
    return audited(TERMINAL_SESSION, host_name, Action::terminal, std::format("login shell {}x{}", cols, rows), std::move(result));
}

Result<FileOutput> Service::file(std::string_view session, const std::string& host_name, const std::string& path_in, FileOp op, std::stop_token stop) {
    constexpr Action ACTIONS[] = {Action::read, Action::list, Action::write, Action::edit};
    const auto action = ACTIONS[op.index()];
    std::string target = path_in;
    auto result = [&]() -> Result<FileOutput> {
        const auto host = this->host(host_name);
        if (!host) return fail(Errc::rejected, "host `" + host_name + "` is not configured");
        auto path = check(host->limits, action, path_in);
        if (!path) return std::unexpected(path.error());
        target = *path;
        const auto max = host->limits.max_file_bytes;
        if (const auto* w = std::get_if<WriteOp>(&op); w && w->content.size() > max)
            return fail(Errc::invalid_argument, std::format("file {} is {} bytes, over the {} byte limit", *path, w->content.size(), max));
        if (const auto* e = std::get_if<EditOp>(&op); e && e->old_text.empty()) return fail(Errc::invalid_argument, "edit needs a non-empty `old` string");
        if (stop.stop_requested()) return cancelled();
        auto conn = pool_->get(*host, stop);
        if (!conn) return std::unexpected(conn.error());
        auto& c = **conn;
        auto real = real_target(*host, c, *path, std::holds_alternative<WriteOp>(op), target);
        if (!real) return std::unexpected(real.error());
        FileOutput out{.op = std::string(to_string(action)), .path = *real};
        if (action == Action::list) {
            auto listed = detail::sftp_list(c, *real);
            if (!listed) return std::unexpected(listed.error());
            constexpr std::string_view KINDS[] = {"other", "file", "dir", "symlink"};
            for (const auto& [name, a] : *listed)
                out.entries.push_back(json::Object{{"name", name}, {"kind", KINDS[a.type <= 3 ? a.type : 0]}, {"size", a.size}, {"mtime", std::uint64_t{a.mtime}},
                                                   {"permissions", std::uint64_t{a.permissions & 07777u}}});
            return out;
        }
        std::string data;
        if (const auto* w = std::get_if<WriteOp>(&op)) data = w->content;
        else {
            auto bytes = detail::sftp_read(c, *real, max);
            if (!bytes) return std::unexpected(bytes.error());
            data = std::move(*bytes);
        }
        const bool utf8 = runtime::text::valid_utf8(data);
        if (action == Action::read) {
            out.bytes = data.size();
            out.encoding = utf8 ? "utf8" : "base64";
            out.content = utf8 ? std::move(data) : detail::b64_encode(data);
            return out;
        }
        std::string detail = std::format("{} bytes", data.size());
        if (const auto* e = std::get_if<EditOp>(&op)) {
            if (!utf8) return fail(Errc::invalid_argument, "edit of " + *real + ": file is not UTF-8 text");
            auto edited = apply_edit(data, e->old_text, e->new_text);
            if (!edited) return fail(Errc::invalid_argument, "edit of " + *real + ": " + edited.error().msg);
            if (edited->size() > max) return fail(Errc::invalid_argument, std::format("file {} is {} bytes, over the {} byte limit", *real, edited->size(), max));
            data = std::move(*edited);
            detail = "replace \"" + std::string(runtime::text::clip(e->old_text, 200)) + "\" with \"" + std::string(runtime::text::clip(e->new_text, 200)) + "\"";
        }
        if (auto ok = approve(session, *host, action, *real, std::move(detail), stop); !ok) return std::unexpected(ok.error());
        auto atomic = detail::sftp_write(c, *real, data);
        if (!atomic) return std::unexpected(atomic.error());
        out.bytes = data.size();
        out.atomic = *atomic;
        return out;
    }();
    if (!result && stop.stop_requested()) result = cancelled();
    return audited(session, host_name, action, target, std::move(result));
}

// ---- tools ----

namespace {

// Runs `work` on its own thread; cancelling the awaiting coroutine stops its token, so the
// cancellation is still audited.
template <typename T> contracts::Awaitable<T> detached(std::function<T(std::stop_token)> work) {
    co_return co_await asio::async_initiate<const asio::use_awaitable_t<>&, void(T)>(
        [](auto handler, std::function<T(std::stop_token)> work) {
            std::stop_source stop;
            auto slot = asio::get_associated_cancellation_slot(handler);
            if (slot.is_connected()) slot.assign([stop](asio::cancellation_type) mutable { stop.request_stop(); });
            std::thread([done = runtime::Completion(std::move(handler)), work = std::move(work), stop]() mutable {
                T result = work(stop.get_token());
                std::move(done).complete(std::move(result));
            }).detach();
        },
        asio::use_awaitable, std::move(work));
}

std::optional<std::string> opt_str(const json::Value& v, std::string_view key) {
    const auto* f = v.find(key);
    return f && f->as_string() ? std::optional(*f->as_string()) : std::nullopt;
}

// One tool: `run` gets the session, the arguments and a stop token.
class ServiceTool final : public contracts::DynTool {
  public:
    using Run = std::function<contracts::ToolResult(std::string session, const json::Value& args, std::stop_token stop)>;
    ServiceTool(contracts::HostToolSpec spec, Run run) : spec_(std::move(spec)), run_(std::move(run)) {}
    contracts::HostToolSpec spec() const override { return spec_; }
    contracts::ToolAnnotations annotations() const override { return {std::nullopt, false, true}; }
    contracts::Awaitable<contracts::ToolResult> call(const contracts::CallCtx& ctx, json::Value args) const override {
        if (!args.is_object() || !opt_str(args, "host")) co_return std::unexpected(std::format("invalid arguments for `{}`: missing field `host`", spec_.name));
        co_return co_await detached<contracts::ToolResult>([run = run_, session = ctx.session_id, args = std::move(args)](std::stop_token stop) {
            return run(session, args, stop);
        });
    }

  private:
    contracts::HostToolSpec spec_;
    Run run_;
};

// The JSON the model reads; a tool error when `failed`.
contracts::ToolResult output(const Result<json::Value>& r, bool failed) {
    if (!r) return contracts::ToolOutput::error(r.error().msg);
    auto text = json::dump_pretty(*r);
    return failed ? contracts::ToolOutput::error(std::move(text)) : contracts::ToolOutput::text(std::move(text));
}

constexpr std::string_view BASH_SCHEMA = R"j({"type":"object","properties":{"host":{"type":"string","description":"Host name from the Remote hosts list."},)j"
    R"j("command":{"type":"string","description":"Shell command, run by the remote user's login shell."},)j"
    R"j("cwd":{"type":["string","null"],"description":"Absolute directory to run the command in."},)j"
    R"j("timeout_secs":{"type":["integer","null"],"minimum":0,"description":"Seconds before the command is stopped."}},"required":["host","command"]})j";
constexpr std::string_view FILE_SCHEMA = R"j({"type":"object","properties":{"host":{"type":"string","description":"Host name from the Remote hosts list."},)j"
    R"j("op":{"type":"string","enum":["read","write","list","edit"]},"path":{"type":"string","description":"Absolute path on the host."},)j"
    R"j("content":{"type":["string","null"],"description":"`write`: the new file content."},)j"
    R"j("encoding":{"type":["string","null"],"enum":["utf8","base64",null],"description":"`write`: how `content` is encoded. Defaults to `utf8`."},)j"
    R"j("old":{"type":["string","null"],"description":"`edit`: exact text to replace; must occur exactly once."},)j"
    R"j("new":{"type":["string","null"],"description":"`edit`: replacement text."}},"required":["host","op","path"]})j";

Result<FileOp> file_op(const json::Value& a) {
    const auto op = opt_str(a, "op").value_or("");
    const auto missing = [&](std::string_view field) { return fail(Errc::invalid_argument, std::format("`{}` is required for op `{}`", field, op)); };
    if (op == "read") return ReadOp{};
    if (op == "list") return ListOp{};
    if (op == "write") {
        auto content = opt_str(a, "content");
        if (!content) return missing("content");
        const auto encoding = opt_str(a, "encoding").value_or("utf8");
        if (encoding == "utf8") return WriteOp{std::move(*content)};
        auto decoded = encoding == "base64" ? detail::b64_decode(*content) : std::nullopt;
        if (!decoded) return fail(Errc::invalid_argument, encoding == "base64" ? "`content` is not valid base64" : "unknown encoding `" + encoding + "`");
        return WriteOp{std::move(*decoded)};
    }
    if (op == "edit") {
        auto old_text = opt_str(a, "old"), new_text = opt_str(a, "new");
        if (!old_text) return missing("old");
        if (!new_text) return missing("new");
        return EditOp{std::move(*old_text), std::move(*new_text)};
    }
    return fail(Errc::invalid_argument, "unknown variant `" + op + "`, expected one of `read`, `write`, `list`, `edit`");
}

} // namespace

contracts::ToolSet tool_set(std::shared_ptr<Service> service) {
    contracts::ToolSet set;
    set.add(std::make_shared<ServiceTool>(
        contracts::HostToolSpec{std::string(REMOTE_BASH),
                                "Run a shell command on a configured SSH host. Returns stdout, stderr and the exit status. Subject to the host's "
                                "limits and the user's approval.",
                                std::string(BASH_SCHEMA)},
        [service](std::string session, const json::Value& a, std::stop_token stop) -> contracts::ToolResult {
            const auto command = opt_str(a, "command");
            if (!command) return std::unexpected(std::string("invalid arguments for `remote_bash`: missing field `command`"));
            const auto* t = a.find("timeout_secs");
            auto r = service->bash(session, *opt_str(a, "host"), *command, opt_str(a, "cwd"), t ? t->as_u64() : std::nullopt, stop);
            if (!r) return output(std::unexpected(r.error()), true);
            return output(r->to_json(), r->exit_status != std::optional<std::uint32_t>(0));
        }));
    set.add(std::make_shared<ServiceTool>(
        contracts::HostToolSpec{std::string(REMOTE_FILE),
                                "Read, list, write or edit a file on a configured SSH host. `edit` replaces one exact, unique occurrence of `old` "
                                "with `new`. Writes are atomic where the server allows.",
                                std::string(FILE_SCHEMA)},
        [service](std::string session, const json::Value& a, std::stop_token stop) -> contracts::ToolResult {
            auto op = file_op(a);
            if (!op) return std::unexpected(op.error().msg);
            auto r = service->file(session, *opt_str(a, "host"), opt_str(a, "path").value_or(""), std::move(*op), stop);
            return output(r ? Result<json::Value>(r->to_json()) : std::unexpected(r.error()), false);
        }));
    return set;
}

// ---- loopback MCP ----

Result<RemoteHttp> RemoteHttp::start(contracts::ToolSet tools, runtime::Executor& exec) {
    auto tokens = std::make_shared<Tokens>();
    auto auth = [tokens](const mcp::HttpHeaders& headers) -> std::optional<contracts::CallCtx> {
        for (const auto& [name, value] : headers) {
            if (detail::lower(name) != "authorization") continue;
            std::lock_guard lock(tokens->mu);
            const auto it = value.starts_with("Bearer ") ? tokens->by_token.find(value.substr(7)) : tokens->by_token.end();
            if (it == tokens->by_token.end()) return std::nullopt;
            return contracts::CallCtx{it->second};
        }
        return std::nullopt;
    };
    const auto server = mcp::ToolSetMcp(std::move(tools), SERVER_NAME)
                            .with_instructions("Work on SSH hosts that do not run the app. Host names come from the user's Remote hosts list.");
    auto http = server.serve_http(exec, "127.0.0.1", 0, std::move(auth));
    if (!http) return fail(Errc::io, http.error().to_string());
    auto url = http->url();
    return RemoteHttp(std::make_unique<mcp::ToolSetMcpHttp>(std::move(*http)), std::move(tokens), std::move(url));
}

RemoteHttp::RemoteHttp(std::unique_ptr<mcp::ToolSetMcpHttp> server, std::shared_ptr<Tokens> tokens, std::string url)
    : server_(std::move(server)), tokens_(std::move(tokens)), url_(std::move(url)) {}
RemoteHttp::RemoteHttp(RemoteHttp&&) noexcept = default;
RemoteHttp& RemoteHttp::operator=(RemoteHttp&&) noexcept = default;
RemoteHttp::~RemoteHttp() { shutdown(); }

contracts::McpServerSpec RemoteHttp::session_spec(std::string_view session_id) const {
    auto token = runtime::text::random_hex(32);
    {
        std::lock_guard lock(tokens_->mu);
        tokens_->by_token.insert_or_assign(token, std::string(session_id));
    }
    return contracts::McpServerSpec{std::string(SERVER_NAME), contracts::McpHttp{url_, {{"Authorization", "Bearer " + token}}}};
}

void RemoteHttp::forget(std::string_view session_id) const {
    std::lock_guard lock(tokens_->mu);
    std::erase_if(tokens_->by_token, [&](const auto& entry) { return entry.second == session_id; });
}

void RemoteHttp::shutdown() {
    if (server_) server_->stop();
}

} // namespace loa::remote
