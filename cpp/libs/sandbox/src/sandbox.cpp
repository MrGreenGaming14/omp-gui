// The stub client, the `sandbox_task` tool with its worker session, the run log and the service.

#include "loa/sandbox/sandbox.hpp"

#include <asio.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/concurrent_channel.hpp>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <format>
#include <map>
#include <thread>

#include "loa/contracts/tools.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/sink.hpp"
#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"
#include "proto.hpp"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace loa::sandbox {

namespace json = runtime::json;
using contracts::Awaitable;
using contracts::ToolResult;

// ---- client ----

namespace {
// Answers to one request; `closed` once it is done or the stub disconnected.
struct Route {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<wire::Msg> queue;
    bool closed = false;
};

std::unexpected<Error> disconnected() { return fail(Errc::closed, "the sandbox stub disconnected"); }
} // namespace

struct Client::State {
    std::mutex mutex;
    bool open = true;
    std::map<std::uint32_t, std::shared_ptr<Route>> routes;
    std::atomic<std::uint32_t> next{1};

    void push(std::uint32_t id, std::optional<wire::Msg> msg, bool done) {
        std::shared_ptr<Route> route;
        {
            std::scoped_lock lock(mutex);
            auto it = routes.find(id);
            if (it == routes.end()) return; // the caller stopped listening
            route = it->second;
            if (done) routes.erase(it);
        }
        {
            std::scoped_lock lock(route->mutex);
            if (msg) route->queue.push_back(std::move(*msg));
            route->closed |= done;
        }
        route->ready.notify_all();
    }
};

Result<std::shared_ptr<Client>> Client::connect(Channel channel) {
    std::string buf;
    auto magic = wire::skip_to_magic(channel);
    if (!magic) return std::unexpected(magic.error());
    auto got = *magic ? wire::read_frame(channel, buf) : Result<bool>(false);
    if (!got) return std::unexpected(got.error());
    if (!*got) return disconnected();
    auto hello = wire::decode(buf);
    if (!hello) return std::unexpected(hello.error());
    if (hello->tag != wire::Tag::ready || hello->id != wire::VERSION)
        return fail(Errc::protocol, std::format("sandbox: stub speaks protocol {}, the host speaks {}", hello->id, wire::VERSION));
    auto state = std::make_shared<State>();
    // Hands each answer to its request until the stream ends, then closes every route.
    std::thread([channel, state] {
        std::string buf;
        for (;;) {
            auto more = wire::read_frame(channel, buf);
            if (!more || !*more) break;
            auto msg = wire::decode(buf);
            if (!msg) break;
            const bool done = msg->tag != wire::Tag::out && msg->tag != wire::Tag::err;
            state->push(msg->id, std::move(*msg), done);
        }
        std::vector<std::uint32_t> left;
        {
            std::scoped_lock lock(state->mutex);
            state->open = false;
            for (const auto& [id, _] : state->routes) left.push_back(id);
        }
        for (const auto id : left) state->push(id, std::nullopt, true);
    }).detach();
    return std::make_shared<Client>(std::move(channel), std::move(state));
}

Result<ExecOutput> Client::exec(ExecRequest exec) const {
    const auto id = state_->next.fetch_add(1);
    auto route = std::make_shared<Route>();
    {
        std::scoped_lock lock(state_->mutex);
        if (!state_->open) return disconnected();
        state_->routes.emplace(id, route);
    }
    {
        std::scoped_lock lock(write_mutex_);
        if (!channel_.write(wire::frame(wire::Msg{.tag = wire::Tag::exec, .id = id, .exec = std::move(exec)}))) return disconnected();
    }
    ExecOutput out;
    std::unique_lock lock(route->mutex);
    for (;;) {
        route->ready.wait(lock, [&] { return !route->queue.empty() || route->closed; });
        if (route->queue.empty()) return disconnected();
        auto msg = std::move(route->queue.front());
        route->queue.pop_front();
        if (msg.tag == wire::Tag::out) out.out += msg.data;
        else if (msg.tag == wire::Tag::err) out.err += msg.data;
        else if (msg.tag == wire::Tag::exit) return out.status = msg.status, out;
        else return fail(Errc::rejected, "sandbox: " + (msg.tag == wire::Tag::error ? msg.data : "unexpected answer"));
    }
}

Result<std::string> Client::run(ExecRequest exec) const {
    auto out = this->exec(std::move(exec));
    if (!out) return std::unexpected(out.error());
    if (out->status.success()) return std::move(out->out);
    const auto code = out->status.code ? std::to_string(*out->status.code) : std::string("none");
    return fail(Errc::rejected, std::format("sandbox: exit status {}: {}", code, wire::lossy(out->err, true)));
}

Result<> Client::shutdown() const {
    std::scoped_lock lock(write_mutex_);
    if (!channel_.write(wire::frame(wire::Msg{.tag = wire::Tag::shutdown}))) return disconnected();
    return {};
}

// ---- JSON ----

namespace {

// Reads the fields of a JSON object; the first problem sticks.
struct Fields {
    const json::Value& v;
    std::string error = v.is_object() ? "" : "expected an object";

    const json::Value* get(std::string_view key, bool required) {
        const auto* f = v.is_object() ? v.find(key) : nullptr;
        if ((!f || f->is_null()) && required && error.empty()) error = std::format("missing field `{}`", key);
        return f && !f->is_null() ? f : nullptr;
    }
    template <typename T> std::optional<T> take(std::string_view key, std::optional<T> value, std::string_view expected) {
        if (!value && error.empty()) error = std::format("field `{}` must be {}", key, expected);
        return value;
    }
    std::optional<std::string> str(std::string_view key, bool required = false) {
        const auto* f = get(key, required);
        return f ? take(key, f->as_string() ? std::optional(*f->as_string()) : std::nullopt, "a string") : std::nullopt;
    }
    std::optional<bool> boolean(std::string_view key) {
        const auto* f = get(key, false);
        return f ? take(key, f->as_bool() ? std::optional(*f->as_bool()) : std::nullopt, "a boolean") : std::nullopt;
    }
    std::optional<std::uint64_t> u64(std::string_view key, std::uint64_t max = ~std::uint64_t{0}) {
        const auto* f = get(key, false);
        auto n = f ? f->as_u64() : std::nullopt;
        return f ? take(key, n && *n <= max ? n : std::nullopt, "an unsigned integer") : std::nullopt;
    }
    std::optional<std::uint32_t> u32(std::string_view key) {
        auto n = u64(key, 0xffffffffu);
        return n ? std::optional(static_cast<std::uint32_t>(*n)) : std::nullopt;
    }
    Result<> done(std::string_view what) {
        if (error.empty()) return {};
        return fail(Errc::invalid_argument, std::format("invalid {}: {}", what, error));
    }
};

json::Value opt(const std::optional<std::string>& v) { return v ? json::Value(*v) : json::Value(nullptr); }

constexpr std::string_view PATH_FIELDS[] = {"firecracker_kernel", "firecracker_rootfs", "vm_disk", "vm_kernel"};
std::optional<fs::path>& path_field(Config& c, std::size_t i) {
    std::optional<fs::path>* fields[] = {&c.firecracker_kernel, &c.firecracker_rootfs, &c.vm_disk, &c.vm_kernel};
    return *fields[i];
}

} // namespace

json::Value Config::to_json() const {
    json::Object out{{"docker_image", docker_image}, {"docker_network", docker_network}};
    for (std::size_t i = 0; i < std::size(PATH_FIELDS); ++i) {
        const auto& p = path_field(const_cast<Config&>(*this), i);
        out.emplace_back(std::string(PATH_FIELDS[i]), p ? json::Value(p->string()) : json::Value(nullptr));
    }
    out.emplace_back("ssh_hosts", json::Array(ssh_hosts.begin(), ssh_hosts.end()));
    return out;
}

Result<Config> Config::from_json(const json::Value& value) {
    Fields f{value};
    Config c;
    c.docker_image = f.str("docker_image").value_or(c.docker_image);
    c.docker_network = f.boolean("docker_network").value_or(false);
    for (std::size_t i = 0; i < std::size(PATH_FIELDS); ++i) {
        if (auto p = f.str(PATH_FIELDS[i])) path_field(c, i) = fs::path(*p);
    }
    if (const auto* hosts = f.get("ssh_hosts", false)) {
        for (const auto& host : hosts->as_array() ? *hosts->as_array() : json::Array{}) {
            if (host.as_string()) c.ssh_hosts.push_back(*host.as_string());
            else if (f.error.empty()) f.error = "field `ssh_hosts` must hold strings";
        }
        if (!hosts->is_array() && f.error.empty()) f.error = "field `ssh_hosts` must be a sequence";
    }
    if (auto ok = f.done("sandbox settings"); !ok) return std::unexpected(ok.error());
    return c;
}

Result<Config> Config::load(const fs::path& path) {
    auto bytes = runtime::fs::read_optional(path);
    if (!bytes) return std::unexpected(bytes.error());
    if (!*bytes) return Config{};
    auto parsed = json::parse(**bytes);
    if (!parsed) return fail(Errc::parse, "invalid sandbox settings: " + parsed.error().msg);
    return from_json(*parsed);
}

Result<> Config::save(const fs::path& path) const { return runtime::fs::write_json_atomic(path, to_json()); }

Result<TaskArgs> TaskArgs::from_json(const json::Value& value) {
    Fields f{value};
    TaskArgs a;
    a.task = f.str("task", true).value_or("");
    const auto kind = f.str("kind", true).value_or("local");
    if (auto k = parse_kind(kind)) a.kind = *k;
    else if (f.error.empty()) f.error = std::format("unknown sandbox kind `{}`", kind);
    if (const auto* o = f.get("options", false)) {
        Fields of{*o};
        a.options = {of.str("image"), of.str("host"), of.str("peer"), of.boolean("network"), of.u32("memory_mib"), of.u32("cpus")};
        if (f.error.empty() && !of.error.empty()) f.error = "options: " + of.error;
    }
    a.isolation = f.boolean("isolation").value_or(false);
    a.agent = f.str("agent");
    a.model_role = f.str("model_role");
    if (auto ok = f.done("arguments"); !ok) return std::unexpected(ok.error());
    if (a.task.find_first_not_of(" \t\n\r\f\v") == std::string::npos) return fail(Errc::invalid_argument, "invalid arguments: task must not be empty");
    return a;
}

json::Value TaskResult::to_json() const {
    return json::Object{{"session_id", session_id}, {"final_message", opt(final_message)}, {"patch", opt(patch)}};
}

// ---- runs ----

std::optional<std::string_view> RunEntry::pending_patch() const {
    const auto* f = std::get_if<Finished>(&state);
    if (f && f->patch && !f->applied && !f->patch->empty()) return *f->patch;
    return std::nullopt;
}

std::vector<RunEntry> RunLog::entries() const {
    std::scoped_lock lock(mutex_);
    return entries_;
}

std::optional<RunEntry> RunLog::get(std::uint64_t run) const {
    std::scoped_lock lock(mutex_);
    const auto it = std::ranges::find(entries_, run, [](const RunEntry& e) { return e.run.run; });
    return it == entries_.end() ? std::nullopt : std::optional(*it);
}

std::size_t RunLog::running() const {
    std::scoped_lock lock(mutex_);
    return static_cast<std::size_t>(std::ranges::count_if(entries_, [](const RunEntry& e) { return std::holds_alternative<Running>(e.state); }));
}

void RunLog::on_change(std::function<void(const RunEntry&)> sink) {
    std::scoped_lock lock(mutex_);
    sinks_.push_back(std::move(sink));
}

void RunLog::update(std::uint64_t run, const std::function<void(RunEntry&)>& change, std::optional<Run> start) {
    std::optional<RunEntry> changed;
    std::vector<std::function<void(const RunEntry&)>> sinks;
    {
        std::scoped_lock lock(mutex_);
        if (start) entries_.push_back(RunEntry{std::move(*start), Running{}});
        const auto it = std::ranges::find(entries_, run, [](const RunEntry& e) { return e.run.run; });
        if (it == entries_.end()) return;
        change(*it);
        changed = *it;
        sinks = sinks_;
    }
    for (const auto& sink : sinks) sink(*changed);
}

void RunLog::mark_applied(std::uint64_t run) {
    update(run, [](RunEntry& e) {
        if (auto* f = std::get_if<Finished>(&e.state)) f->applied = true;
    });
}

std::optional<std::string> final_message(const core::Dom& dom) {
    std::optional<std::string> last;
    for (const auto& n : dom.iter()) {
        if (n.kind == core::ElementKind::Message && n.str_attr(core::attr::ROLE) == core::as_str(core::Role::Assistant) &&
            n.str_attr(core::attr::KIND) != core::as_str(core::MessageKind::Thinking))
            last = n.text;
    }
    return last;
}

// ---- tools ----

namespace {

// Most bytes of output returned to the model per stream.
constexpr std::size_t OUTPUT_LIMIT = 64 * 1024;
constexpr std::string_view PREAMBLE =
    "You are working inside a sandbox. Use sandbox_bash, sandbox_read, sandbox_write and sandbox_list for every "
    "command and file operation; paths are relative to the workspace root. End with a short report of what you did.";
// Tools of the harness itself that act on the host, switched off for a worker.
constexpr std::string_view HOST_TOOLS_TO_DISABLE[] = {"bash", "read", "write", "edit", "grep", "find", "glob", "ast_grep", "ast_edit", "eval",
                                                      "lsp",  "debug", "browser", "computer", "task", "fetch", "notebook", "ssh", "ask"};

// A tool whose blocking `run` goes to a worker thread.
class FnTool final : public contracts::DynTool {
  public:
    using Run = std::function<Result<std::string>(const json::Value&)>;
    FnTool(contracts::HostToolSpec spec, Run run) : spec_(std::move(spec)), run_(std::move(run)) {}
    contracts::HostToolSpec spec() const override { return spec_; }
    Awaitable<ToolResult> call(const contracts::CallCtx&, json::Value args) const override {
        auto out = co_await runtime::offload([this, args = std::move(args)] { return run_(args); });
        if (!out) co_return std::unexpected(out.error().msg);
        co_return contracts::ToolOutput::text(std::move(*out));
    }

  private:
    contracts::HostToolSpec spec_;
    Run run_;
};

std::string object_schema(std::string_view properties, std::string_view required) {
    return std::format(R"j({{"type":"object","properties":{{{}}},"required":[{}],"additionalProperties":false}})j", properties, required);
}

// Each non-empty stream (cut at `OUTPUT_LIMIT`), then how the command ended.
std::string bash_report(const ExecOutput& out) {
    std::string text;
    for (const auto& [name, bytes] : {std::pair{"stdout", &out.out}, std::pair{"stderr", &out.err}}) {
        if (bytes->empty()) continue;
        const auto cut = std::min(bytes->size(), OUTPUT_LIMIT);
        text += std::format("<{}>\n{}\n</{}>\n", name, wire::lossy(std::string_view(*bytes).substr(0, cut)), name);
        if (cut < bytes->size()) text += std::format("[{} cut at {} of {} bytes]\n", name, OUTPUT_LIMIT, bytes->size());
    }
    const auto& s = out.status;
    return text + (s.timed_out ? "killed: timed out"
                   : s.code    ? std::format("exit code: {}", *s.code)
                   : s.signal  ? std::format("killed by signal {}", *s.signal)
                               : "exit status unknown");
}

Result<std::string> text_of(Result<std::string> out) {
    if (!out) return out;
    return wire::lossy(*out);
}

// `sandbox_bash`, `sandbox_read`, `sandbox_write` and `sandbox_list`, answered by the stub behind `client`.
std::shared_ptr<contracts::ToolSet> stub_tools(std::shared_ptr<const Client> c) {
    auto tools = std::make_shared<contracts::ToolSet>();
    const auto add = [&](std::string_view name, std::string_view desc, std::string schema, FnTool::Run run) {
        tools->add(std::make_shared<FnTool>(contracts::HostToolSpec{std::string(name), std::string(desc), std::move(schema)}, std::move(run)));
    };
    add("sandbox_bash", "Runs a shell command inside the sandbox, in the workspace. Returns stdout, stderr and the exit code.",
        object_schema(R"j("command":{"type":"string","description":"Script for /bin/sh -c (cmd /C on Windows)"},"cwd":{"type":["string","null"],"description":"Directory relative to the workspace"},"timeout_ms":{"type":["integer","null"],"minimum":0})j",
                      R"j("command")j"),
        [c](const json::Value& v) -> Result<std::string> {
            Fields f{v};
            auto exec = ExecRequest::shell(f.str("command", true).value_or(""));
            exec.cwd = f.str("cwd");
            exec.timeout_ms = f.u64("timeout_ms");
            if (auto ok = f.done("arguments"); !ok) return std::unexpected(ok.error());
            auto out = c->exec(std::move(exec));
            if (!out) return std::unexpected(out.error());
            return bash_report(*out);
        });
    add("sandbox_read", "Reads a file in the sandbox workspace.",
        object_schema(R"j("path":{"type":"string"},"limit":{"type":["integer","null"],"minimum":0,"description":"Most bytes to read"})j", R"j("path")j"),
        [c](const json::Value& v) -> Result<std::string> {
            Fields f{v};
            auto path = f.str("path", true).value_or("");
            auto limit = f.u64("limit");
            if (auto ok = f.done("arguments"); !ok) return std::unexpected(ok.error());
            return text_of(c->run(ExecRequest::shell(limit ? std::format("head -c {} -- \"$1\"", *limit) : "cat -- \"$1\"", {path})));
        });
    add("sandbox_write", "Writes a file in the sandbox workspace, creating parent directories.",
        object_schema(R"j("path":{"type":"string"},"content":{"type":"string"})j", R"j("path","content")j"),
        [c](const json::Value& v) -> Result<std::string> {
            Fields f{v};
            auto path = f.str("path", true).value_or("");
            auto exec = ExecRequest::shell(R"sh(mkdir -p -- "$(dirname -- "$1")" && cat > "$1")sh", {path});
            exec.stdin_data = f.str("content", true).value_or("");
            if (auto ok = f.done("arguments"); !ok) return std::unexpected(ok.error());
            const auto len = exec.stdin_data->size();
            if (auto done = c->run(std::move(exec)); !done) return std::unexpected(done.error());
            return std::format("wrote {} bytes to {}", len, path);
        });
    add("sandbox_list", "Lists a directory in the sandbox workspace.",
        object_schema(R"j("path":{"type":["string","null"],"description":"Defaults to the workspace root"})j", ""),
        [c](const json::Value& v) -> Result<std::string> {
            Fields f{v};
            auto path = f.str("path").value_or(".");
            if (auto ok = f.done("arguments"); !ok) return std::unexpected(ok.error());
            return text_of(c->run(ExecRequest::shell(R"(ls -Al -- "$1")", {path})));
        });
    return tools;
}

// ---- the worker ----

using Approvals = asio::experimental::concurrent_channel<void(asio::error_code, core::NodeId)>;

// Forwards commits to the journal and keeps a DOM for the final message. Approval requests go to
// `approvals`: nobody watches a worker, and its tools only reach the sandbox the user already
// approved with the `sandbox_task` call.
class Mirror final : public core::PatchSink {
  public:
    Mirror(std::shared_ptr<core::PatchSink> inner, std::shared_ptr<Approvals> approvals) : inner_(std::move(inner)), approvals_(std::move(approvals)) {}

    std::expected<core::Patch, core::CommitError> commit_at(core::Draft draft, std::int64_t ts) override {
        std::scoped_lock lock(mutex_); // held across the commit so patches reach the mirror in sequence
        auto patch = inner_->commit_at(std::move(draft), ts);
        if (!patch) return patch;
        if (auto applied = dom_.apply(*patch); !applied) return std::unexpected(core::commit_error::Apply{applied.error()});
        const auto* node = dom_.get(patch->node);
        if (node && node->kind == core::ElementKind::Decision && node->str_attr(core::attr::KIND) == core::as_str(core::DecisionKind::Approval) &&
            node->str_attr(core::attr::STATUS) == core::as_str(core::DecisionStatus::Waiting) &&
            (std::holds_alternative<core::op::Insert>(patch->op) ||
             (std::holds_alternative<core::op::Set>(patch->op) && std::get<core::op::Set>(patch->op).name == core::attr::STATUS)))
            (void)approvals_->try_send(asio::error_code{}, patch->node);
        return patch;
    }
    std::optional<std::string> final() const {
        std::scoped_lock lock(mutex_);
        return final_message(dom_);
    }

  private:
    std::shared_ptr<core::PatchSink> inner_;
    std::shared_ptr<Approvals> approvals_;
    mutable std::mutex mutex_;
    core::Dom dom_;
};

Error adapter_error(const contracts::AdapterError& e) { return Error(Errc::unknown, e.message()); }

// Everything one `sandbox_task` tool needs, copied from the service when the session starts.
struct Task {
    std::shared_ptr<const contracts::Adapter> adapter;
    contracts::SessionConfig templ;
    WorkerJournal journal;
    Machine machine;
    Config config;
    std::shared_ptr<RunLog> runs;
    std::vector<Kind> kinds;
};

// Runs the worker session to the end of its first turn in the empty `harness_cwd`; its pending
// approvals are answered `allow_once`.
Awaitable<Result<std::optional<std::string>>> run_worker(const Task& t, std::shared_ptr<contracts::ToolSet> tools, std::string session_id,
                                                         fs::path harness_cwd, TaskArgs args) {
    auto config = t.templ;
    config.session_id = session_id;
    config.cwd = std::move(harness_cwd);
    if (args.model_role) config.model_role = args.model_role;
    const auto extra = args.agent ? args.agent : t.templ.context;
    config.context = extra ? std::format("{}\n\n{}", PREAMBLE, *extra) : std::string(PREAMBLE);
    config.mcp_servers.clear();
    config.host_tools = tools->specs();
    config.host_tool_handler = tools;
    for (const auto tool : HOST_TOOLS_TO_DISABLE) {
        if (std::ranges::find(config.disabled_tools, tool) == config.disabled_tools.end()) config.disabled_tools.emplace_back(tool);
    }
    auto approvals = std::make_shared<Approvals>(co_await asio::this_coro::executor, 1024);
    auto inner = t.journal(session_id);
    if (!inner) co_return std::unexpected(inner.error());
    auto mirror = std::make_shared<Mirror>(std::move(*inner), approvals);
    auto started = co_await t.adapter->start(std::move(config), mirror);
    if (!started) co_return std::unexpected(adapter_error(started.error()));
    const std::shared_ptr<contracts::HarnessSession> session = std::move(*started);
    const auto by = t.templ.node;
    auto run = [&]() -> Awaitable<contracts::Result<>> {
        if (auto sent = co_await session->send(contracts::Prompt{args.task, {}, by}); !sent) co_return sent;
        co_return co_await session->wait_idle();
    };
    // The mirror keeps the sender, so this only ends on a failed answer (or when `run` wins).
    auto allow = [&]() -> Awaitable<contracts::Result<>> {
        for (;;) {
            auto [ec, decision] = co_await approvals->async_receive(asio::as_tuple(asio::use_awaitable));
            if (ec) co_return contracts::Result<>{};
            contracts::Answer answer{{std::string(core::answer::ALLOW_ONCE)}, std::nullopt, by};
            if (auto answered = co_await session->answer(decision, std::move(answer)); !answered) co_return answered;
        }
    };
    using namespace asio::experimental::awaitable_operators;
    auto first = co_await (run() || allow());
    auto result = std::visit([](auto r) { return r; }, std::move(first));
    auto shutdown = co_await session->shutdown();
    if (!result) co_return std::unexpected(adapter_error(result.error()));
    if (!shutdown) co_return std::unexpected(adapter_error(shutdown.error()));
    co_return mirror->final();
}

// Unique in this process, so containers, remote directories and worker sessions never collide.
std::atomic<std::uint64_t> NEXT_RUN{1};

// Starts the sandbox, runs the worker on it, copies the work back and always stops the sandbox.
Awaitable<Result<TaskResult>> work(const Task& t, const Provider& provider, std::string name, std::string worker, TaskArgs args) {
    std::unique_ptr<Checkout> checkout;
    if (args.isolation) {
        auto created = co_await runtime::offload([&] { return Checkout::create(t.templ.cwd); });
        if (!created) co_return std::unexpected(created.error());
        checkout = std::move(*created);
    }
    const auto workspace = checkout ? checkout->path() : t.templ.cwd;
    // Never inherit the host adapter's env (which can contain API keys).
    auto started = co_await runtime::offload([&] { return provider.start(t.machine, t.config, Spec{name, workspace, {}, args.options}); });
    if (!started) co_return std::unexpected(started.error());
    std::shared_ptr<Sandbox> sandbox = std::move(*started);
    const bool copied = sandbox->mode == WorkspaceMode::copied;
    auto inner = [&]() -> Awaitable<Result<TaskResult>> {
        auto client = co_await runtime::offload([&]() -> Result<std::shared_ptr<Client>> {
            auto c = Client::connect(sandbox->channel);
            if (c && copied) {
                if (auto in = copy_in(**c, workspace); !in) return std::unexpected(in.error());
            }
            return c;
        });
        if (!client) co_return std::unexpected(client.error());
        // The harness needs a host cwd that shows nothing of the host or the checkout.
        auto harness_dir = runtime::TempDir::create();
        if (!harness_dir) co_return std::unexpected(harness_dir.error());
        auto final = co_await run_worker(t, stub_tools(*client), worker, harness_dir->path(), std::move(args));
        if (!final) co_return std::unexpected(final.error());
        co_return co_await runtime::offload([&]() -> Result<TaskResult> {
            if (auto out = copied ? copy_out(**client, workspace) : Result<>{}; !out) return std::unexpected(out.error());
            if (auto down = (*client)->shutdown(); !down) return std::unexpected(down.error());
            std::optional<std::string> patch;
            if (checkout) {
                auto bytes = checkout->patch();
                if (!bytes) return std::unexpected(bytes.error());
                patch = wire::lossy(*bytes);
            }
            return TaskResult{worker, std::move(*final), std::move(patch)};
        });
    };
    auto result = co_await inner();
    auto stopped = co_await runtime::offload([&] { return sandbox->stop(); });
    if (result && !stopped) co_return std::unexpected(stopped.error());
    co_return result;
}

Awaitable<Result<TaskResult>> execute(std::shared_ptr<const Task> t, TaskArgs args) {
    const auto* provider = find_provider(args.kind);
    if (!provider || std::ranges::find(t->kinds, args.kind) == t->kinds.end())
        co_return fail(Errc::not_found, std::format("no provider for sandbox kind `{}`", to_string(args.kind)));
    const auto run = NEXT_RUN.fetch_add(1);
    // With the start time, ids stay unique across app restarts and machines too.
    const auto started = runtime::time::now_ms();
    auto worker = std::format("{}-sandbox-{:x}-{}", t->templ.session_id, started, run);
    t->runs->update(run, [](RunEntry&) {}, Run{run, t->templ.session_id, worker, args.kind, args.task, args.isolation, t->templ.cwd});
    auto result = co_await work(*t, *provider, std::format("loa-sbx-{}-{:x}-{}", ::getpid(), started, run), std::move(worker), std::move(args));
    t->runs->update(run, [&](RunEntry& e) {
        if (result) e.state = Finished{result->final_message, result->patch, result->patch ? patch_files(*result->patch) : std::vector<PatchFile>{}};
        else e.state = Failed{result.error().msg};
    });
    co_return result;
}

class TaskTool final : public contracts::DynTool {
  public:
    TaskTool(std::shared_ptr<const Task> task, contracts::HostToolSpec spec) : task_(std::move(task)), spec_(std::move(spec)) {}
    contracts::HostToolSpec spec() const override { return spec_; }
    Awaitable<ToolResult> call(const contracts::CallCtx&, json::Value json) const override {
        auto args = TaskArgs::from_json(json);
        if (!args) co_return std::unexpected(args.error().msg);
        auto result = co_await execute(task_, std::move(*args));
        if (!result) co_return std::unexpected(result.error().msg);
        co_return contracts::ToolOutput::text(json::dump(result->to_json()));
    }

  private:
    std::shared_ptr<const Task> task_;
    contracts::HostToolSpec spec_;
};

} // namespace

std::vector<ProviderStatus> Service::probe() const {
    std::vector<ProviderStatus> out;
    for (const auto& p : providers()) out.push_back(p.check(machine_, config_, true));
    return out;
}

std::optional<std::pair<contracts::HostToolSpec, std::shared_ptr<const contracts::HostTools>>> Service::host_tool(
    std::shared_ptr<const contracts::Adapter> adapter, const contracts::SessionConfig& templ) const {
    auto task = std::make_shared<Task>(Task{std::move(adapter), templ, journal_, machine_, config_, runs_, {}});
    // The worker gets the sandbox tools instead; nothing of the parent's host tools may reach it.
    task->templ.host_tools.clear();
    task->templ.host_tool_handler = nullptr;
    std::string kinds, available;
    for (const auto& p : providers()) {
        if (p.check(machine_, config_, false).availability != Availability::ready) continue;
        task->kinds.push_back(p.kind);
        kinds += std::format("{}\"{}\"", kinds.empty() ? "" : ",", to_string(p.kind));
        available += std::format("\n- {}: {}", to_string(p.kind), p.describe(machine_, config_));
    }
    if (task->kinds.empty()) return std::nullopt;
    contracts::HostToolSpec spec{
        std::string(TASK_TOOL),
        "Run a task as a worker agent whose commands and file operations happen inside a sandbox; its model calls stay on "
        "this host. Returns the worker's final message. With isolation (the workspace must be a git repository) the worker "
        "works on an isolated checkout and the result carries `patch`, a unified diff of its changes, while the workspace "
        "stays untouched. Without isolation the worker changes the workspace itself.\nSandboxes available here:" + available,
        object_schema(
            std::format(R"j("task":{{"type":"string","description":"Complete instructions for the worker"}},"kind":{{"type":"string","enum":[{}]}},)j"
                        R"j("options":{{"type":["object","null"],"properties":{{"image":{{"type":["string","null"],"description":"Container image (docker)"}},)j"
                        R"j("host":{{"type":["string","null"],"description":"SSH host alias or user@host (ssh)"}},"peer":{{"type":["string","null"],"description":"Node key or name of the peer (peer)"}},)j"
                        R"j("network":{{"type":["boolean","null"],"description":"Allow network access (docker, firecracker, vm)"}},"memory_mib":{{"type":["integer","null"],"minimum":0}},"cpus":{{"type":["integer","null"],"minimum":0}}}}}},)j"
                        R"j("isolation":{{"type":"boolean","default":false,"description":"Work on an isolated checkout and return a patch"}},)j"
                        R"j("agent":{{"type":["string","null"],"description":"Instructions of the agent the worker plays"}},"model_role":{{"type":["string","null"]}})j",
                        kinds),
            R"j("task","kind")j")};
    auto tools = std::make_shared<contracts::ToolSet>();
    tools->add(std::make_shared<TaskTool>(task, spec));
    return std::pair{std::move(spec), std::shared_ptr<const contracts::HostTools>(std::move(tools))};
}

} // namespace loa::sandbox
