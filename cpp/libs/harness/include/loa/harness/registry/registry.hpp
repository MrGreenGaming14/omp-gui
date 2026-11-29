#pragma once

// One `HarnessFactory` per harness, so the app builds adapters and asks about behavior by id.

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/contracts/account.hpp"

namespace loa::harness::registry {

struct HarnessEnv {
    // This node's key, written to `<session node>`.
    std::string node;
    std::filesystem::path omp_dir;
};

// omp's `--approval-mode` values; the first is what app sessions start on.
inline constexpr std::array<std::string_view, 4> OMP_APPROVAL_MODES{"always-ask", "always-ask-cached", "write", "yolo"};

struct AcpAgent {
    std::string_view name;
    std::span<const std::string_view> args;
};
inline constexpr std::array<std::string_view, 1> ACP_OPENCODE_ARGS{"acp"};
inline constexpr std::array<std::string_view, 1> ACP_GEMINI_ARGS{"--experimental-acp"};
// ACP agents known by command line, tried in order.
inline constexpr std::array<AcpAgent, 2> ACP_AGENTS{AcpAgent{"opencode", ACP_OPENCODE_ARGS},
                                                    AcpAgent{"gemini", ACP_GEMINI_ARGS}};

struct AcpLaunch {
    std::filesystem::path program;
    std::vector<std::string> args;
    // Set when no known agent is on `PATH`.
    std::optional<std::string> missing_hint;
    friend bool operator==(const AcpLaunch&, const AcpLaunch&) = default;
};

// `exe` (with a known agent's arguments when its stem matches), else the first known agent on
// `path_var` (default `PATH`), else the first known one with a missing hint.
[[nodiscard]] AcpLaunch acp_launch(std::optional<std::filesystem::path> exe,
                                   std::optional<std::string_view> path_var = std::nullopt);

// `$variable` when set and non-empty, else `$HOME/default`, else `default`.
[[nodiscard]] std::filesystem::path config_dir(const char* variable, std::string_view fallback);

struct HarnessBuild {
    std::function<std::shared_ptr<loa::contracts::Adapter>(const HarnessEnv&, std::optional<std::filesystem::path>)> adapter;
    std::function<std::shared_ptr<loa::contracts::HarnessAccount>(const HarnessEnv&, std::optional<std::filesystem::path>)> account;
};

struct HarnessEntry {
    std::string_view id, label, icon, program;
    loa::contracts::HarnessTraits traits;
};

// Every harness in display order: omp, claude-code, codex, opencode, acp, omp2.
[[nodiscard]] std::span<const HarnessEntry> entries() noexcept;

void register_build(std::string_view id, HarnessBuild build);

// Every harness's factory in display order; unregistered ones build nothing (null).
[[nodiscard]] std::vector<std::shared_ptr<loa::contracts::HarnessFactory>> factories(const HarnessEnv& env);

} // namespace loa::harness::registry

namespace loa::harness {
using registry::factories;
using registry::HarnessEnv;
} // namespace loa::harness
