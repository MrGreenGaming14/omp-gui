#pragma once

// `NativeCodec`: a harness's own session files, imported, exported and discovered.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/sink.hpp"

namespace loa::harness::kit {

struct NativeSession {
    std::string harness;
    std::filesystem::path path;
    // The harness's project folder name, when it groups sessions by one.
    std::optional<std::string> project, title;
    // Unix milliseconds of the last change.
    std::int64_t modified = 0;
    std::uint64_t size = 0;

    [[nodiscard]] static std::optional<NativeSession> at(std::string_view harness, std::filesystem::path path,
                                                         std::optional<std::string> project,
                                                         std::optional<std::string> title);

    friend bool operator==(const NativeSession&, const NativeSession&) = default;
};

class NativeCodec {
  public:
    virtual ~NativeCodec() = default;
    // Into the empty `sink`, keeping original timestamps.
    [[nodiscard]] virtual loa::contracts::Result<> import(const std::filesystem::path& path, loa::core::PatchSink& sink) const = 0;
    // A native session that imports back to an equal DOM.
    [[nodiscard]] virtual loa::contracts::Result<> export_(const loa::core::Dom& dom, const std::filesystem::path& out) const = 0;
    [[nodiscard]] virtual std::vector<NativeSession> discover(const std::filesystem::path& home) const = 0;
};

// Files exactly `depth` folders below `dir` whose name passes `keep`.
[[nodiscard]] std::vector<std::filesystem::path> walk(const std::filesystem::path& dir, std::size_t depth,
                                                      const std::function<bool(std::string_view)>& keep);

[[nodiscard]] std::optional<std::string> parent_name(const std::filesystem::path& path);

} // namespace loa::harness::kit
