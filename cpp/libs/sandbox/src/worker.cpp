#include "loa/sandbox/worker.hpp"

#include <asio.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/concurrent_channel.hpp>

#include <format>
#include <mutex>

#include "args.hpp"
#include "loa/contracts/schema.hpp"
#include "loa/sandbox/tool.hpp"
#include "process.hpp"

namespace loa::sandbox {

namespace s = contracts::schema;
namespace a = contracts::args;
using contracts::Awaitable;
using contracts::ToolOutput;
using contracts::ToolResult;

namespace {

// Most bytes of output returned to the model per stream.
constexpr std::size_t OUTPUT_LIMIT = 64 * 1024;

constexpr std::string_view PREAMBLE =
    "You are working inside a sandbox. Use sandbox_bash, sandbox_read, sandbox_write and sandbox_list for every "
    "command and file operation; paths are relative to the workspace root. End with a short report of what you did.";

using Approvals = asio::experimental::concurrent_channel<void(asio::error_code, core::NodeId)>;

// Forwards commits to the journal sink and keeps a copy of the DOM for the final message.
// Approval requests go to `approvals`: nobody watches a worker, and its tools only reach the
// sandbox the user already approved with the `sandbox_task` call.
class Mirror final : public core::PatchSink {
  public:
    Mirror(std::shared_ptr<core::PatchSink> inner, std::shared_ptr<Approvals> approvals)
        : inner_(std::move(inner)), approvals_(std::move(approvals)) {}

    std::expected<core::Patch, core::CommitError> commit_at(core::Draft draft, std::int64_t ts) override {
        // Held across the commit so patches reach the mirror in sequence.
        std::scoped_lock lock(mutex_);
        auto patch = inner_->commit_at(std::move(draft), ts);
        if (!patch) return patch;
        if (auto applied = dom_.apply(*patch); !applied) return std::unexpected(core::commit_error::Apply{applied.error()});
        const auto* insert = std::get_if<core::op::Insert>(&patch->op);
        const auto* set = std::get_if<core::op::Set>(&patch->op);
        if (!(insert && insert->kind == core::ElementKind::Decision) && !(set && set->name == core::attr::STATUS)) return patch;
        const auto* node = dom_.get(patch->node);
        if (node && node->kind == core::ElementKind::Decision &&
            node->str_attr(core::attr::KIND) == core::as_str(core::DecisionKind::Approval) &&
            node->str_attr(core::attr::STATUS) == core::as_str(core::DecisionStatus::Waiting)) {
            (void)approvals_->try_send(asio::error_code{}, patch->node);
        }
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

loa::Error adapter_error(const contracts::AdapterError& e) { return loa::Error(ErrorCode::unknown, e.message()); }

struct BashArgs {
    std::string command;
    std::optional<std::string> cwd;
    std::optional<std::uint64_t> timeout_ms;
    static std::string schema() {
        return s::Root("BashArgs", s::Object()
                                       .property("command", s::describe(s::string(), "Script for /bin/sh -c (cmd /C on Windows)"))
                                       .property("cwd", s::describe(s::nullable(s::string()), "Directory relative to the workspace"), false)
                                       .property("timeout_ms", s::nullable(s::unsigned_integer("uint64")), false)
                                       .deny_unknown_fields())
            .dump();
    }
    static std::expected<BashArgs, std::string> from_json(const contracts::Json& json) {
        LOA_CHECK(detail::fields(json, "struct BashArgs", {"command", "cwd", "timeout_ms"}));
        BashArgs out;
        LOA_ARG(out.command, a::string(json, "command"));
        LOA_ARG(out.cwd, a::optional_string(json, "cwd"));
        LOA_ARG(out.timeout_ms, a::optional_u64(json, "timeout_ms"));
        return out;
    }
};

struct ReadArgs {
    std::string path;
    std::optional<std::uint64_t> limit;
    static std::string schema() {
        return s::Root("ReadArgs", s::Object()
                                       .property("path", s::string())
                                       .property("limit", s::describe(s::nullable(s::unsigned_integer("uint64")), "Most bytes to read"), false)
                                       .deny_unknown_fields())
            .dump();
    }
    static std::expected<ReadArgs, std::string> from_json(const contracts::Json& json) {
        LOA_CHECK(detail::fields(json, "struct ReadArgs", {"path", "limit"}));
        ReadArgs out;
        LOA_ARG(out.path, a::string(json, "path"));
        LOA_ARG(out.limit, a::optional_u64(json, "limit"));
        return out;
    }
};

struct WriteArgs {
    std::string path;
    std::string content;
    static std::string schema() {
        return s::Root("WriteArgs", s::Object().property("path", s::string()).property("content", s::string()).deny_unknown_fields()).dump();
    }
    static std::expected<WriteArgs, std::string> from_json(const contracts::Json& json) {
        LOA_CHECK(detail::fields(json, "struct WriteArgs", {"path", "content"}));
        WriteArgs out;
        LOA_ARG(out.path, a::string(json, "path"));
        LOA_ARG(out.content, a::string(json, "content"));
        return out;
    }
};

struct ListArgs {
    std::optional<std::string> path;
    static std::string schema() {
        return s::Root("ListArgs", s::Object()
                                       .property("path", s::describe(s::nullable(s::string()), "Defaults to the workspace root"), false)
                                       .deny_unknown_fields())
            .dump();
    }
    static std::expected<ListArgs, std::string> from_json(const contracts::Json& json) {
        LOA_CHECK(detail::fields(json, "struct ListArgs", {"path"}));
        ListArgs out;
        LOA_ARG(out.path, a::optional_string(json, "path"));
        return out;
    }
};

// One `sandbox_*` tool: `run` answers it through the stub.
template <typename A>
class StubTool final : public contracts::Tool<A> {
  public:
    using Run = Awaitable<ToolResult> (*)(const StubClient& client, A args);
    StubTool(std::shared_ptr<const StubClient> client, std::string_view name, std::string_view description, Run run)
        : client_(std::move(client)), name_(name), description_(description), run_(run) {}
    std::string_view name() const override { return name_; }
    std::string_view description() const override { return description_; }
    Awaitable<ToolResult> run(const contracts::CallCtx&, A args) const override { return run_(*client_, std::move(args)); }

  private:
    std::shared_ptr<const StubClient> client_;
    std::string_view name_, description_;
    Run run_;
};

// Each non-empty stream (cut at `OUTPUT_LIMIT`), then how the command ended.
std::string bash_report(const ExecOutput& out) {
    std::string text;
    const std::pair<std::string_view, const std::string*> streams[] = {{"stdout", &out.stdout_data}, {"stderr", &out.stderr_data}};
    for (const auto& [name, bytes] : streams) {
        if (bytes->empty()) continue;
        const auto cut = std::min(bytes->size(), OUTPUT_LIMIT);
        text += std::format("<{}>\n{}\n</{}>\n", name, detail::lossy(std::string_view(*bytes).substr(0, cut)), name);
        if (cut < bytes->size()) text += std::format("[{} cut at {} of {} bytes]\n", name, OUTPUT_LIMIT, bytes->size());
    }
    const auto& status = out.status;
    if (status.timed_out) text += "killed: timed out";
    else if (status.code) text += std::format("exit code: {}", *status.code);
    else if (status.signal) text += std::format("killed by signal {}", *status.signal);
    else text += "exit status unknown";
    return text;
}

Awaitable<ToolResult> run_bash(const StubClient& client, BashArgs args) {
    auto exec = proto::ExecRequest::shell(args.command);
    exec.cwd = std::move(args.cwd);
    exec.timeout_ms = args.timeout_ms;
    auto out = co_await client.exec(std::move(exec));
    if (!out) co_return std::unexpected(out.error().message());
    co_return ToolOutput::text(bash_report(*out));
}

// The stdout of a script that must succeed, as text.
Awaitable<ToolResult> run_text(const StubClient& client, proto::ExecRequest exec) {
    auto data = co_await client.run(std::move(exec));
    if (!data) co_return std::unexpected(data.error().message());
    co_return ToolOutput::text(detail::lossy(*data));
}

Awaitable<ToolResult> run_read(const StubClient& client, ReadArgs args) {
    const auto script = args.limit ? std::format("head -c {} -- \"$1\"", *args.limit) : std::string("cat -- \"$1\"");
    return run_text(client, proto::ExecRequest::shell(script, {args.path}));
}

Awaitable<ToolResult> run_write(const StubClient& client, WriteArgs args) {
    const auto len = args.content.size();
    auto exec = proto::ExecRequest::shell(R"sh(mkdir -p -- "$(dirname -- "$1")" && cat > "$1")sh", {args.path});
    exec.stdin_data = std::move(args.content);
    auto done = co_await client.run(std::move(exec));
    if (!done) co_return std::unexpected(done.error().message());
    co_return ToolOutput::text(std::format("wrote {} bytes to {}", len, args.path));
}

Awaitable<ToolResult> run_list(const StubClient& client, ListArgs args) {
    return run_text(client, proto::ExecRequest::shell(R"(ls -Al -- "$1")", {args.path.value_or(".")}));
}

} // namespace

std::optional<std::string> final_message(const core::Dom& dom) {
    std::optional<std::string> last;
    for (const auto& n : dom.iter()) {
        if (n.kind == core::ElementKind::Message && n.str_attr(core::attr::ROLE) == core::as_str(core::Role::Assistant) &&
            n.str_attr(core::attr::KIND) != core::as_str(core::MessageKind::Thinking)) {
            last = n.text;
        }
    }
    return last;
}

std::shared_ptr<contracts::ToolSet> sandbox_tools(const std::shared_ptr<const StubClient>& client) {
    auto tools = std::make_shared<contracts::ToolSet>();
    tools->add(std::make_shared<StubTool<BashArgs>>(
        client, "sandbox_bash", "Runs a shell command inside the sandbox, in the workspace. Returns stdout, stderr and the exit code.",
        run_bash));
    tools->add(std::make_shared<StubTool<ReadArgs>>(client, "sandbox_read", "Reads a file in the sandbox workspace.", run_read));
    tools->add(std::make_shared<StubTool<WriteArgs>>(client, "sandbox_write",
                                                     "Writes a file in the sandbox workspace, creating parent directories.", run_write));
    tools->add(std::make_shared<StubTool<ListArgs>>(client, "sandbox_list", "Lists a directory in the sandbox workspace.", run_list));
    return tools;
}

Awaitable<Result<std::optional<std::string>>> run_worker(const contracts::Adapter& adapter, const contracts::SessionConfig& templ,
                                                        const WorkerJournal& journal, std::shared_ptr<contracts::ToolSet> tools,
                                                        std::string session_id, std::filesystem::path harness_cwd,
                                                        SandboxTaskArgs args) {
    auto config = templ;
    config.session_id = session_id;
    config.cwd = std::move(harness_cwd);
    if (args.model_role) config.model_role = args.model_role;
    const auto extra = args.agent ? args.agent : templ.context;
    config.context = extra ? std::format("{}\n\n{}", PREAMBLE, *extra) : std::string(PREAMBLE);
    config.mcp_servers.clear();
    config.host_tools = tools->specs();
    config.host_tool_handler = tools;
    for (const auto tool : HOST_TOOLS_TO_DISABLE) {
        if (std::ranges::find(config.disabled_tools, tool) == config.disabled_tools.end()) config.disabled_tools.emplace_back(tool);
    }

    auto approvals = std::make_shared<Approvals>(co_await asio::this_coro::executor, 1024);
    auto inner = journal.open(session_id);
    if (!inner) co_return std::unexpected(inner.error());
    auto mirror = std::make_shared<Mirror>(std::move(*inner), approvals);
    auto started = co_await adapter.start(std::move(config), mirror);
    if (!started) co_return std::unexpected(adapter_error(started.error()));
    const std::shared_ptr<contracts::HarnessSession> session = std::move(*started);
    const auto by = templ.node;
    auto task = std::move(args.task);

    auto run = [&]() -> Awaitable<contracts::Result<>> {
        if (auto sent = co_await session->send(contracts::Prompt{task, {}, by}); !sent) co_return sent;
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

} // namespace loa::sandbox
