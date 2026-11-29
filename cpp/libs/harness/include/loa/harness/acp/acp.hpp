#pragma once

// Generic Agent Client Protocol adapter: drives any agent that speaks ACP v1 (JSON-RPC 2.0
// over stdio), one agent process per session. `session/update`s map onto the DOM through
// `AcpMapper`; permission requests become approval decisions; `fs/*` and `terminal/*`
// requests are served by `Host` inside the session cwd.

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/harness/acp/host.hpp"
#include "loa/harness/acp/mapper.hpp"

namespace loa::harness::acp {

inline constexpr std::string_view HARNESS = "acp";

// `file://` and the path with every byte outside the unreserved set and `/` percent-encoded.
[[nodiscard]] std::string file_uri(const std::filesystem::path& path);

// The `session/prompt` content blocks: the text, then one `resource_link` per attachment.
[[nodiscard]] std::vector<Json> prompt_blocks(const loa::contracts::Prompt& prompt);

class AcpSession final : public loa::contracts::HarnessSession {
  public:
    struct Impl;
    explicit AcpSession(std::unique_ptr<Impl> impl);
    // Kills the agent.
    ~AcpSession() override;

    [[nodiscard]] std::string native_id() const;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<>> send(loa::contracts::Prompt prompt) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<>> interrupt() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<>> answer(loa::core::NodeId decision,
                                                                            loa::contracts::Answer answer) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<>> set_mode(loa::core::SessionMode mode) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<std::vector<loa::contracts::HarnessModel>>> models() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<>> set_model(loa::contracts::ModelSelection selection) const override;
    [[nodiscard]] std::string_view harness() const override { return HARNESS; }
    [[nodiscard]] loa::contracts::SessionState state() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<>> wait_idle() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<>> shutdown() const override;

    std::unique_ptr<Impl> impl_;
};

// One instance serves one agent command line.
class AcpAdapter final : public loa::contracts::Adapter {
  public:
    AcpAdapter(std::filesystem::path program, std::vector<std::string> args)
        : program_(std::move(program)), args_(std::move(args)) {}
    AcpAdapter(const AcpAdapter& other);

    // Says `hint` instead of "not found" when the program is missing.
    [[nodiscard]] AcpAdapter with_missing_hint(std::string hint) && {
        missing_ = std::move(hint);
        return std::move(*this);
    }

    // What every ACP agent is guaranteed to have (stdio MCP servers included).
    [[nodiscard]] static loa::contracts::Capabilities base_capabilities();

    [[nodiscard]] std::string_view harness() const override { return HARNESS; }
    // Starts the agent and runs `initialize`, with the agent's name and version as the detail.
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Availability> availability() const override;
    [[nodiscard]] loa::contracts::Capabilities capabilities() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>> start(
        loa::contracts::SessionConfig config, std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>> resume(
        loa::contracts::SessionConfig config, const loa::core::Dom& dom, std::shared_ptr<loa::core::PatchSink> sink) const override;

    struct Ops;

  private:
    friend struct Ops;
    std::filesystem::path program_;
    std::vector<std::string> args_;
    mutable std::mutex mutex_;
    // What the last `initialize` and `session/new` taught: plan mode, model listing.
    mutable std::optional<std::pair<bool, bool>> learned_;
    std::optional<std::string> missing_;
};

// Registers the acp build strategy in `registry::factories()`.
void register_factory();

} // namespace loa::harness::acp

namespace loa::harness {
using acp::AcpAdapter;
using acp::AcpMapper;
using acp::AcpSession;
} // namespace loa::harness
