#include "loa/sandbox/provider.hpp"

#include <asio.hpp>

#include <algorithm>
#include <format>

#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/sandbox/providers.hpp"
#include "process.hpp"

namespace loa::sandbox {

namespace {
constexpr std::string_view KIND_NAMES[] = {"local", "docker", "firecracker", "vm", "ssh", "peer"};

detail::Spawn to_spawn(const HostCommand& command) {
    return detail::Spawn{command.program, command.args, command.cwd, command.clear_env, command.env};
}
} // namespace

std::string_view as_str(SandboxKind kind) noexcept { return KIND_NAMES[static_cast<std::size_t>(kind)]; }

std::optional<SandboxKind> parse_kind(std::string_view name) noexcept {
    const auto it = std::ranges::find(KIND_NAMES, name);
    if (it == std::end(KIND_NAMES)) return std::nullopt;
    return static_cast<SandboxKind>(it - std::begin(KIND_NAMES));
}

ProcessSandbox::ProcessSandbox(std::unique_ptr<detail::Process> child, Channel channel, WorkspaceMode mode,
                               std::optional<Teardown> teardown, std::string_view provider)
    : child_(std::move(child)), channel_(std::move(channel)), mode_(mode), teardown_(std::move(teardown)), provider_(provider) {}

ProcessSandbox::~ProcessSandbox() {
    if (teardown_) {
        auto spec = to_spawn(teardown_->command);
        spec.kill_on_drop = false;
        (void)detail::Process::spawn(spec);
    }
    channel_.reset();
}

Result<> ProcessSandbox::stop_blocking() {
    if (auto teardown = std::exchange(teardown_, std::nullopt)) {
        auto out = detail::run(to_spawn(teardown->command));
        if (!out) return std::unexpected(error::provider(provider_, std::format("teardown failed ({})", out.error().message())));
        const auto err = detail::lossy_trim(out->err);
        if (!out->success() && (teardown->gone.empty() || err.find(teardown->gone) == std::string::npos)) {
            return std::unexpected(error::provider(
                provider_, std::format("teardown failed ({}: {})", detail::status_string(out->status), err.substr(0, err.find('\n')))));
        }
    }
    channel_.reset();
    auto exited = child_->try_wait();
    if (!exited) return std::unexpected(exited.error());
    if (!*exited) child_->kill();
    if (auto waited = child_->wait(); !waited) return std::unexpected(waited.error());
    return {};
}

contracts::Awaitable<Result<>> ProcessSandbox::stop() {
    co_return co_await runtime::offload([this] { return stop_blocking(); });
}

Result<std::unique_ptr<ProcessSandbox>> process(std::string_view provider, const HostCommand& command, WorkspaceMode mode,
                                                std::optional<Teardown> teardown) {
    auto spec = to_spawn(command);
    spec.in = spec.out = detail::Stdio::piped;
    auto child = detail::Process::spawn(spec);
    if (!child) return std::unexpected(child.error());
    auto proc = std::make_unique<detail::Process>(std::move(*child));
    Channel channel{std::make_unique<FdReader>(proc->take_stdout()), std::make_unique<FdWriter>(proc->take_stdin())};
    return std::make_unique<ProcessSandbox>(std::move(proc), std::move(channel), mode, std::move(teardown), provider);
}

Machine Machine::self() { return Machine{find_stub(), nullptr}; }

std::optional<std::filesystem::path> Machine::which(std::string_view name) const { return runtime::exec::which(name); }

bool Machine::kvm() const { return runtime::exec::kvm_available(); }

const ProviderFactory& provider_factory(SandboxKind kind) {
    return *std::ranges::find(provider_factories(), kind, &ProviderFactory::kind);
}

} // namespace loa::sandbox
