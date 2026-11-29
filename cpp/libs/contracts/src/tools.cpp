#include "loa/contracts/tools.hpp"

#include <algorithm>

namespace loa::contracts {

namespace json = loa::runtime::json;

ToolOutput ToolOutput::text(std::string text) { return {{TextBlock{std::move(text)}}, false}; }
ToolOutput ToolOutput::error(std::string text) { return {{TextBlock{std::move(text)}}, true}; }

std::string ToolOutput::joined_text() const {
    std::string out;
    for (const auto& block : blocks) {
        const auto* text = std::get_if<TextBlock>(&block);
        if (!text) continue;
        if (!out.empty()) out += '\n';
        out += text->text;
    }
    return out;
}

const ToolSpec* find_tool(std::span<const ToolSpec> tools, std::string_view name) {
    auto it = std::ranges::find(tools, name, &ToolSpec::name);
    return it == tools.end() ? nullptr : &*it;
}

Result<ToolOutput> call_tool(std::span<const ToolSpec> tools, const CallCtx& ctx, std::string_view name,
                             std::string_view args) {
    const ToolSpec* tool = find_tool(tools, name);
    if (!tool || !tool->run) return fail(Errc::not_found, "unknown tool `" + std::string(name) + "`");
    Json parsed = json::Object{};
    if (args.find_first_not_of(" \t\r\n") != std::string_view::npos) {
        auto value = json::parse(args);
        if (!value) return fail(Errc::invalid_argument, value.error().msg);
        parsed = std::move(*value);
    }
    auto out = tool->run(ctx, parsed);
    if (out && out->is_error) return fail(Errc::rejected, out->joined_text());
    return out;
}

namespace args {

Result<std::string> string(const Json& json, std::string_view name) {
    if (auto s = opt_string(json, name)) return *s;
    return fail(Errc::invalid_argument, "missing string field `" + std::string(name) + "`");
}
std::optional<std::string> opt_string(const Json& json, std::string_view name) {
    const Json* v = json.find(name);
    return v && v->as_string() ? std::optional(*v->as_string()) : std::nullopt;
}
std::optional<std::int64_t> opt_int(const Json& json, std::string_view name) {
    const Json* v = json.find(name);
    return v ? v->as_i64() : std::nullopt;
}
std::optional<bool> opt_bool(const Json& json, std::string_view name) {
    const Json* v = json.find(name);
    return v && v->as_bool() ? std::optional(*v->as_bool()) : std::nullopt;
}

} // namespace args

} // namespace loa::contracts
