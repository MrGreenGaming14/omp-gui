#pragma once

// Non-command frames the host writes: answers to UI requests and results of host tool callbacks.

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/harness/omp/rpc/event.hpp"

namespace loa::harness::omp::rpc {

// One answer to an `ask` question.
struct AskAnswer {
    std::string id;
    std::vector<std::string> selected_options;
    std::optional<std::string> custom_input;
    LOA_OMP_EQ(AskAnswer);
};

// An `extension_ui_response`: `Value` answers `select`, `input` or `editor`, `Confirmed`
// answers `confirm`, `Cancelled` dismisses any dialog (`timed_out`: the host's own deadline),
// `Answers` answers `ask`, one entry per question in request order.
namespace ui_response {
struct Value { std::string id; std::string value; LOA_OMP_EQ(Value); };
struct Confirmed { std::string id; bool confirmed = false; LOA_OMP_EQ(Confirmed); };
struct Cancelled { std::string id; bool timed_out = false; LOA_OMP_EQ(Cancelled); };
struct Answers { std::string id; std::vector<AskAnswer> answers; LOA_OMP_EQ(Answers); };
} // namespace ui_response

using UiResponse = std::variant<ui_response::Value, ui_response::Confirmed, ui_response::Cancelled, ui_response::Answers>;

[[nodiscard]] Json to_json(const UiResponse& response);

struct TextContent { std::string text; LOA_OMP_EQ(TextContent); };

// One block of a host tool result, what the model sees: `{"type":"text","text":…}` or an image.
using ToolContent = std::variant<TextContent, ImageContent>;

[[nodiscard]] inline ToolContent text_content(std::string text) { return TextContent{std::move(text)}; }

// Outcome of a host tool call; `is_error` surfaces the text blocks as a tool error.
struct HostToolOutput {
    std::vector<ToolContent> content;
    bool is_error = false;
    std::optional<Json> details;

    [[nodiscard]] static HostToolOutput ok(std::string text) { return blocks({text_content(std::move(text))}); }
    [[nodiscard]] static HostToolOutput error(std::string text) { return {{text_content(std::move(text))}, true, std::nullopt}; }
    [[nodiscard]] static HostToolOutput blocks(std::vector<ToolContent> content) { return {std::move(content), false, std::nullopt}; }

    // The `host_tool_result` frame answering callback `id`.
    [[nodiscard]] Json result_json(std::string_view id) const;
    LOA_OMP_EQ(HostToolOutput);
};

} // namespace loa::harness::omp::rpc
