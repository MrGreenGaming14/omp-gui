#include "loa/sandbox/tool.hpp"

#include <unistd.h>

#include <asio.hpp>

#include <atomic>
#include <format>

#include "args.hpp"
#include "loa/contracts/schema.hpp"
#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"
#include "loa/sandbox/client.hpp"
#include "loa/sandbox/isolation.hpp"
#include "loa/sandbox/sync.hpp"
#include "loa/sandbox/worker.hpp"
#include "process.hpp"

namespace loa::sandbox {

namespace s = contracts::schema;
namespace json = runtime::json;
namespace a = contracts::args;
using contracts::Awaitable;

namespace {
// Unique in this process, so containers, remote directories and worker sessions never collide.
std::atomic<std::uint64_t> NEXT_RUN{1};
constexpr std::size_t EVENT_CAPACITY = 256;
} // namespace

json::Value SandboxOptions::schema() {
    return s::Object()
        .description("Per call options from the `sandbox_task` arguments. Each provider reads the ones that apply to it and "
                     "falls back to its own configuration.")
        .property("image", s::describe(s::nullable(s::string()), "Container image (docker)."), false)
        .property("host", s::describe(s::nullable(s::string()), "SSH host alias or `user@host` (ssh)."), false)
        .property("peer", s::describe(s::nullable(s::string()), "Node key or name of the peer (peer)."), false)
        .property("network", s::describe(s::nullable(s::boolean()), "Allow network access from inside the sandbox (docker, firecracker, vm)."), false)
        .property("memory_mib", s::nullable(s::unsigned_integer("uint32")), false)
        .property("cpus", s::nullable(s::unsigned_integer("uint32")), false)
        .deny_unknown_fields()
        .to_json();
}

std::expected<SandboxOptions, std::string> SandboxOptions::from_json(const json::Value& value) {
    LOA_CHECK(detail::fields(value, "struct SandboxOptions", {"image", "host", "peer", "network", "memory_mib", "cpus"}));
    SandboxOptions o;
    LOA_ARG(o.image, a::optional_string(value, "image"));
    LOA_ARG(o.host, a::optional_string(value, "host"));
    LOA_ARG(o.peer, a::optional_string(value, "peer"));
    LOA_ARG(o.network, a::optional_bool(value, "network"));
    LOA_ARG(o.memory_mib, detail::optional_u32(value, "memory_mib"));
    LOA_ARG(o.cpus, detail::optional_u32(value, "cpus"));
    return o;
}

std::string SandboxTaskArgs::schema() {
    std::vector<std::string_view> kinds;
    for (const auto kind : SANDBOX_KINDS) kinds.push_back(as_str(kind));
    auto object = s::Object()
                      .description("One sandbox task's arguments.")
                      .property("task", s::describe(s::string(), "Complete instructions for the worker"))
                      .property("kind", s::string_enum(kinds))
                      .property("options", s::ref("SandboxOptions"), false)
                      .property("isolation", s::describe(s::with_default(s::boolean(), false), "Work on an isolated checkout and return a patch"), false)
                      .property("agent", s::describe(s::nullable(s::string()), "Instructions of the agent the worker plays"), false)
                      .property("model_role", s::nullable(s::string()), false)
                      .deny_unknown_fields();
    return s::Root("SandboxTaskArgs", std::move(object)).define("SandboxOptions", SandboxOptions::schema()).dump();
}

std::expected<SandboxTaskArgs, std::string> SandboxTaskArgs::from_json(const contracts::Json& value) {
    LOA_CHECK(detail::fields(value, "struct SandboxTaskArgs", {"task", "kind", "options", "isolation", "agent", "model_role"}));
    SandboxTaskArgs args;
    LOA_ARG(args.task, a::string(value, "task"));
    std::string kind;
    LOA_ARG(kind, a::string(value, "kind"));
    const auto parsed = parse_kind(kind);
    if (!parsed) {
        std::string list;
        for (const auto k : SANDBOX_KINDS) list += std::format("{}`{}`", list.empty() ? "" : ", ", as_str(k));
        return std::unexpected(std::format("unknown variant `{}`, expected one of {}", kind, list));
    }
    args.kind = *parsed;
    if (const auto* options = value.find("options"); options && !options->is_null()) LOA_ARG(args.options, SandboxOptions::from_json(*options));
    std::optional<bool> isolation;
    LOA_ARG(isolation, a::optional_bool(value, "isolation"));
    args.isolation = isolation.value_or(false);
    LOA_ARG(args.agent, a::optional_string(value, "agent"));
    LOA_ARG(args.model_role, a::optional_string(value, "model_role"));
    return args;
}

json::Value SandboxTaskResult::to_json() const {
    const auto opt = [](const std::optional<std::string>& v) { return v ? json::Value(*v) : json::Value(nullptr); };
    return json::Object{{"session_id", session_id}, {"final_message", opt(final_message)}, {"patch", opt(patch)}};
}

std::expected<SandboxTaskResult, std::string> SandboxTaskResult::from_json(const json::Value& value) {
    if (auto ok = a::object(value, "struct SandboxTaskResult"); !ok) return std::unexpected(ok.error());
    SandboxTaskResult r;
    LOA_ARG(r.session_id, a::string(value, "session_id"));
    LOA_ARG(r.final_message, a::optional_string(value, "final_message"));
    LOA_ARG(r.patch, a::optional_string(value, "patch"));
    return r;
}

std::optional<SandboxEvent> SandboxEvents::Receiver::recv(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    if (!ready_.wait_for(lock, timeout, [&] { return !queue_.empty(); })) return std::nullopt;
    auto event = std::move(queue_.front());
    queue_.pop_front();
    return event;
}

void SandboxEvents::send(const SandboxEvent& event) {
    std::scoped_lock lock(mutex_);
    std::erase_if(receivers_, [](const auto& weak) { return weak.expired(); });
    for (const auto& weak : receivers_) {
        auto receiver = weak.lock();
        if (!receiver) continue;
        {
            std::scoped_lock queue_lock(receiver->mutex_);
            if (receiver->queue_.size() == EVENT_CAPACITY) receiver->queue_.pop_front();
            receiver->queue_.push_back(event);
        }
        receiver->ready_.notify_all();
    }
}

std::shared_ptr<SandboxEvents::Receiver> SandboxEvents::subscribe() {
    auto receiver = std::make_shared<Receiver>();
    std::scoped_lock lock(mutex_);
    receivers_.push_back(receiver);
    return receiver;
}

SandboxTask::SandboxTask(std::shared_ptr<const contracts::Adapter> adapter, contracts::SessionConfig templ,
                         std::shared_ptr<const WorkerJournal> journal, std::vector<std::shared_ptr<SandboxProvider>> providers,
                         std::shared_ptr<SandboxEvents> events)
    : adapter_(std::move(adapter)), template_(std::move(templ)), journal_(std::move(journal)), events_(std::move(events)) {
    for (auto& provider : providers) providers_.insert_or_assign(provider->kind(), std::move(provider));
    std::string available;
    for (const auto& [kind, provider] : providers_) {
        available += std::format("{}- {}: {}", available.empty() ? "" : "\n", as_str(kind), provider->describe());
    }
    description_ = std::format(
        "Run a task as a worker agent whose commands and file operations happen inside a sandbox; its model calls stay on "
        "this host. Returns the worker's final message. With isolation (the workspace must be a git repository) the worker "
        "works on an isolated checkout and the result carries `patch`, a unified diff of its changes, while the workspace "
        "stays untouched. Without isolation the worker changes the workspace itself.\nSandboxes available here:\n{}",
        available);
}

std::vector<SandboxKind> SandboxTask::kinds() const {
    std::vector<SandboxKind> out;
    for (const auto& [kind, _] : providers_) out.push_back(kind);
    return out;
}

Awaitable<Result<SandboxTaskResult>> SandboxTask::execute(SandboxTaskArgs args) const {
    if (args.task.find_first_not_of(" \t\n\r\f\v") == std::string::npos) co_return std::unexpected(error::args("task must not be empty"));
    const auto found = providers_.find(args.kind);
    if (found == providers_.end()) co_return std::unexpected(error::no_provider(as_str(args.kind)));
    const auto run = NEXT_RUN.fetch_add(1, std::memory_order_relaxed);
    // With the start time, ids stay unique across app restarts too.
    const auto started = runtime::time::now_ms();
    auto worker = std::format("{}-sandbox-{:x}-{}", template_.session_id, started, run);
    events_->send(event::Started{SandboxRun{run, template_.session_id, worker, args.kind, args.task, args.isolation, template_.cwd}});
    // Names containers and remote directories: unique across processes and machines.
    auto name = std::format("loa-sbx-{}-{:x}-{}", ::getpid(), started, run);
    auto result = co_await work(found->second, std::move(name), std::move(worker), std::move(args));
    if (result) events_->send(event::Finished{run, result->final_message, result->patch});
    else events_->send(event::Failed{run, result.error().message()});
    co_return result;
}

Awaitable<Result<SandboxTaskResult>> SandboxTask::work(std::shared_ptr<SandboxProvider> provider, std::string name,
                                                      std::string worker, SandboxTaskArgs args) const {
    std::optional<IsolatedCheckout> checkout;
    if (args.isolation) {
        auto created = co_await runtime::offload([cwd = template_.cwd] { return IsolatedCheckout::create(cwd); });
        if (!created) co_return std::unexpected(created.error());
        checkout.emplace(std::move(*created));
    }
    const auto workspace = checkout ? checkout->path() : template_.cwd;
    // Never inherit the host adapter's env (which can contain API keys).
    auto started = co_await provider->start(SandboxSpec{std::move(name), workspace, {}, args.options});
    if (!started) co_return std::unexpected(started.error());
    auto sandbox = std::move(*started);
    const bool copied = sandbox->workspace_mode() == WorkspaceMode::Copied;

    auto inner = [&]() -> Awaitable<Result<SandboxTaskResult>> {
        auto channel = sandbox->take_channel();
        if (!channel) co_return std::unexpected(error::disconnected());
        auto connected = co_await StubClient::connect(std::move(*channel));
        if (!connected) co_return std::unexpected(connected.error());
        std::shared_ptr<const StubClient> client = std::move(*connected);
        if (copied) {
            auto in = co_await runtime::offload([&] { return sync::copy_in(*client, workspace); });
            if (!in) co_return std::unexpected(in.error());
        }
        // The harness needs a host cwd that shows nothing of the host or the checkout.
        auto harness_dir = runtime::TempDir::create();
        if (!harness_dir) co_return std::unexpected(harness_dir.error());
        auto final_message = co_await run_worker(*adapter_, template_, *journal_, sandbox_tools(client), worker,
                                                 harness_dir->path(), std::move(args));
        if (!final_message) co_return std::unexpected(final_message.error());
        if (copied) {
            auto out = co_await runtime::offload([&] { return sync::copy_out(*client, workspace); });
            if (!out) co_return std::unexpected(out.error());
        }
        if (auto down = co_await client->shutdown(); !down) co_return std::unexpected(down.error());
        std::optional<std::string> patch;
        if (checkout) {
            auto bytes = co_await runtime::offload([&] { return checkout->patch(); });
            if (!bytes) co_return std::unexpected(bytes.error());
            patch = detail::lossy(*bytes);
        }
        co_return SandboxTaskResult{worker, std::move(*final_message), std::move(patch)};
    };
    auto result = co_await inner();
    auto stopped = co_await sandbox->stop();
    if (result && !stopped) co_return std::unexpected(stopped.error());
    co_return result;
}

Awaitable<contracts::ToolResult> SandboxTask::run(const contracts::CallCtx&, SandboxTaskArgs args) const {
    auto result = co_await execute(std::move(args));
    if (!result) co_return std::unexpected(result.error().message());
    co_return contracts::ToolOutput::text(json::dump(result->to_json()));
}

} // namespace loa::sandbox

template class loa::contracts::Tool<loa::sandbox::SandboxTaskArgs>;
