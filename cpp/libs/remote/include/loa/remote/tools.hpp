#pragma once

// `remote_bash` and `remote_file` as typed `Tool`s; `tool_set` serves them as host tools and,
// through `ToolSetMcp`, over MCP.

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "loa/contracts/tools.hpp"
#include "loa/remote/service.hpp"

namespace loa::remote {

inline constexpr std::string_view SERVER_NAME = "remote"; // MCP server name
inline constexpr std::string_view REMOTE_BASH = "remote_bash";
inline constexpr std::string_view REMOTE_FILE = "remote_file";

struct BashArgs {
    std::string host;
    std::string command;
    std::optional<std::string> cwd;
    std::optional<std::uint64_t> timeout_secs;

    [[nodiscard]] static std::string schema();
    [[nodiscard]] static std::expected<BashArgs, std::string> from_json(const loa::contracts::Json& json);
};

enum class FileOpName { read, write, list, edit };
enum class Encoding { utf8, base64 };

struct FileArgs {
    std::string host;
    FileOpName op = FileOpName::read;
    std::string path;
    std::optional<std::string> content;  // write
    std::optional<Encoding> encoding;    // write; defaults to utf8
    std::optional<std::string> old_text; // edit: must occur exactly once
    std::optional<std::string> new_text; // edit

    [[nodiscard]] static std::string schema();
    [[nodiscard]] static std::expected<FileArgs, std::string> from_json(const loa::contracts::Json& json);
    // The service request; the `content`/`old`/`new` required errors and the base64 error.
    [[nodiscard]] std::expected<FileRequest, std::string> into_request() &&;
};

// Both tools over `service`.
[[nodiscard]] loa::contracts::ToolSet tool_set(std::shared_ptr<RemoteService> service);

} // namespace loa::remote
