#pragma once

// `omp --mode rpc` on `kit::StdioRpc` with `OmpFrames`: the `ready` handshake and protocol
// negotiation, host callbacks, and everything else delivered in order as `Incoming`.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "loa/harness/kit/rpc.hpp"
#include "loa/harness/omp/rpc/command.hpp"
#include "loa/harness/omp/rpc/event.hpp"
#include "loa/harness/omp/rpc/frames.hpp"
#include "loa/harness/omp/rpc/inbound.hpp"

namespace loa::harness::omp::rpc {

using loa::contracts::Awaitable;
using loa::harness::kit::ExitStatus;

// Protocol versions this client speaks.
inline constexpr std::uint32_t MIN_PROTOCOL = 1;
inline constexpr std::uint32_t MAX_PROTOCOL = 2;

// `--mode` of the child: `rpc-ui` also enables the tool UI context, so the `ask` tool works.
enum class Mode { Rpc, RpcUi };

// Serves calls omp makes back into the host.
class HostHandler {
  public:
    virtual ~HostHandler() = default;
    // Runs a host tool registered with `set_host_tools`. May throw only on cancellation.
    [[nodiscard]] virtual Awaitable<HostToolOutput> tool_call(HostToolCall call) = 0;
};

struct SpawnOptions {
    std::filesystem::path executable = "omp"; // a bare name is looked up on `PATH`
    Mode mode = Mode::Rpc;
    bool no_ui = false; // `--no-ui`: extensions run headless
    std::vector<std::string> args; // after `--mode`
    std::optional<std::filesystem::path> cwd;
    std::vector<std::pair<std::string, std::string>> env;
    std::vector<std::string> env_remove; // variables of this process the child must not inherit
    std::chrono::milliseconds ready_timeout = std::chrono::seconds(60);
    bool negotiate = true; // negotiate protocol v2 when omp offers it
    std::size_t event_capacity = 1024; // frames buffered for `Events` before omp is backpressured
    std::shared_ptr<HostHandler> host;

    SpawnOptions() = default;
    explicit SpawnOptions(std::filesystem::path executable) : executable(std::move(executable)) {}

    SpawnOptions& arg(std::string a) {
        args.push_back(std::move(a));
        return *this;
    }

    [[nodiscard]] loa::runtime::exec::Command command() const;
};

// Everything omp sends that isn't the response to a command of this client. `Ui` dialogs
// need `RpcClient::respond_ui`; `Exited` is always the last item.
namespace incoming {
struct Event { rpc::Event event; LOA_OMP_EQ(Event); };
struct Ui { UiRequest request; LOA_OMP_EQ(Ui); };
struct Exited {
    std::optional<ExitStatus> status;
    std::string stderr;
    friend bool operator==(const Exited& a, const Exited& b) {
        const bool same_status = a.status.has_value() == b.status.has_value() && (!a.status || a.status->raw == b.status->raw);
        return same_status && a.stderr == b.stderr;
    }
};
} // namespace incoming

using Incoming = std::variant<incoming::Event, incoming::Ui, incoming::Exited>;

namespace detail {
struct EventQueue;
struct Inner;
} // namespace detail

// The `Incoming` frames in the order omp wrote them, ending after `incoming::Exited`.
// Dropping it only means nobody listens: responses still flow.
class Events {
  public:
    Events() = default;
    Events(Events&&) noexcept = default;
    Events& operator=(Events&&) noexcept;
    Events(const Events&) = delete;
    Events& operator=(const Events&) = delete;
    ~Events();

    // The next frame; `nullopt` once the stream ended.
    [[nodiscard]] Awaitable<std::optional<Incoming>> recv();

  private:
    friend class RpcClient;
    explicit Events(std::shared_ptr<detail::EventQueue> queue) : queue_(std::move(queue)) {}
    std::shared_ptr<detail::EventQueue> queue_;
};

// Answers UI requests without keeping omp running.
class UiResponder {
  public:
    [[nodiscard]] RpcResult<void> respond(const UiResponse& response) const;

  private:
    friend class RpcClient;
    explicit UiResponder(loa::harness::kit::Writer writer) : writer_(std::move(writer)) {}
    loa::harness::kit::Writer writer_;
};

class RpcClient;

// An `RpcClient` that doesn't keep omp running.
class WeakRpcClient {
  public:
    WeakRpcClient() = default;
    [[nodiscard]] std::optional<RpcClient> upgrade() const;

  private:
    friend class RpcClient;
    explicit WeakRpcClient(std::weak_ptr<detail::Inner> inner) : inner_(std::move(inner)) {}
    std::weak_ptr<detail::Inner> inner_;
};

struct Spawned;

// A running `omp --mode rpc`. Copies talk to the same process, killed with the last copy.
class RpcClient {
  public:
    RpcClient() = default;

    // Starts omp, waits for `ready` and negotiates the protocol version; `RpcError::Version`
    // when omp offers none in `MIN_PROTOCOL..=MAX_PROTOCOL`.
    [[nodiscard]] static Awaitable<RpcResult<Spawned>> spawn(SpawnOptions opts);

    [[nodiscard]] const Ready& ready() const;
    [[nodiscard]] std::uint32_t protocol_version() const;
    [[nodiscard]] bool has_exited() const;

    // A fresh, never reused command id (`c<n>`), for frames that refer to a command (such as
    // a prompt's `prompt_result`) before it is sent with `request_as`.
    [[nodiscard]] std::string reserve_id() const;
    // Sends `command` under `id` and returns the response `data`; missing `data` is `{}`.
    [[nodiscard]] Awaitable<RpcResult<Json>> request_as(std::string id, Command command) const;
    [[nodiscard]] Awaitable<RpcResult<Json>> request(Command command) const;
    // Typed overloads, defined in `typed.hpp` so only their users include Asio.
    template <typename T> [[nodiscard]] Awaitable<RpcResult<T>> request_as(std::string id, Command command) const;
    template <typename T> [[nodiscard]] Awaitable<RpcResult<T>> request(Command command) const;

    [[nodiscard]] RpcResult<void> respond_ui(const UiResponse& response) const;
    [[nodiscard]] UiResponder ui_responder() const;
    [[nodiscard]] WeakRpcClient downgrade() const;

    void kill() const;
    // Closes omp's stdin so it finishes queued work, waits up to `grace`, then kills it.
    [[nodiscard]] Awaitable<RpcResult<std::optional<ExitStatus>>> shutdown(std::chrono::milliseconds grace) const;

  private:
    friend class WeakRpcClient;
    explicit RpcClient(std::shared_ptr<detail::Inner> inner) : inner_(std::move(inner)) {}
    std::shared_ptr<detail::Inner> inner_;
};

struct Spawned {
    RpcClient client;
    Events events;
};

// `<executable> --version`, trimmed.
[[nodiscard]] RpcResult<std::string> omp_version(const std::filesystem::path& executable);

} // namespace loa::harness::omp::rpc
