#include "loa/mcp/host_tools.hpp"

#include <cctype>

#include "loa/mcp/toolkit.hpp"
#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/log.hpp"

namespace loa::mcp::host_tools {

namespace json = loa::runtime::json;
using contracts::ImageBlock;
using contracts::OutputBlock;
using contracts::TextBlock;
using contracts::ToolOutput;

namespace {

std::string field(const json::Value* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value && value->as_string() ? *value->as_string() : std::string();
}

} // namespace

std::string host_tool_name(std::string_view server, std::string_view tool) {
    std::string out;
    for (const char c : std::string(server) + "__" + std::string(tool)) {
        const auto u = static_cast<unsigned char>(c);
        // A continuation byte belongs to a character already replaced by one `_`, as Rust's `chars()` maps it.
        if ((u & 0xC0) == 0x80) continue;
        out.push_back((u < 128 && (std::isalnum(u) || c == '_' || c == '-')) ? c : '_');
    }
    return out;
}

ToolOutput to_output(const model::CallToolResult& result) {
    ToolOutput output;
    auto text = [&](std::string s) { output.blocks.emplace_back(TextBlock{std::move(s)}); };
    for (const auto& block : result.content) {
        const auto kind = field(&block, "type");
        const auto* resource = block.find("resource");
        if (kind == "text") text(field(&block, "text"));
        else if (kind == "image") {
            const auto mime = field(&block, "mimeType");
            if (auto decoded = image(field(&block, "data"), mime)) output.blocks.push_back(std::move(*decoded));
            else text("[undecodable " + mime + " image]");
        } else if (kind == "resource") {
            if (resource && resource->find("text") && resource->find("text")->as_string()) text(*resource->find("text")->as_string());
            else if (resource && resource->find("blob")) text("[binary resource " + field(resource, "uri") + "]");
            else text("[resource]");
        } else if (kind == "resource_link") text("[resource " + field(&block, "uri") + "]");
        else if (kind == "audio") text("[" + field(&block, "mimeType") + " audio]");
        else text("[unsupported content]");
    }
    if (output.blocks.empty() && result.structured_content) text(json::dump(*result.structured_content));
    output.is_error = result.is_error == true;
    return output;
}

std::string text(const ToolOutput& output) {
    std::string out;
    for (const auto& block : output.blocks) {
        if (&block != &output.blocks.front()) out.push_back('\n');
        if (const auto* t = std::get_if<TextBlock>(&block)) out += t->text;
        else out += "[" + std::get<ImageBlock>(block).mime + " image, " + std::to_string(std::get<ImageBlock>(block).data.size()) + " bytes]";
    }
    return out;
}

McpHostTools::McpHostTools(Manager manager, ToolFilter filter) : manager_(std::move(manager)), filter_(std::move(filter)) {
    for (auto& server : manager_.view(filter_)) {
        if (server.status != Status::running()) continue;
        const auto& server_name = server.spec.name;
        for (auto& view : server.tools) {
            if (!view.allowed) continue;
            const auto& tool = view.tool;
            auto name = host_tool_name(server_name, tool.name);
            if (routes_.contains(name)) {
                runtime::log::warn("loa_mcp", name + ": two MCP tools map to the same host tool name; keeping the first");
                continue;
            }
            std::string description = tool.description && !tool.description->empty()
                                          ? "[" + server_name + "] " + *tool.description
                                          : "Tool `" + tool.name + "` of the MCP server `" + server_name + "`";
            specs_.push_back(contracts::HostToolSpec{name, std::move(description), json::dump(json::Value(tool.input_schema))});
            routes_.emplace(std::move(name), std::pair{server_name, tool.name});
        }
    }
}

std::expected<ToolOutput, std::string> McpHostTools::run(std::string_view tool, std::string_view args) const {
    auto route = routes_.find(tool);
    if (route == routes_.end()) return std::unexpected("unknown MCP tool `" + std::string(tool) + "`");
    auto parsed = json::parse(args);
    if (!parsed) return std::unexpected("arguments are not JSON: " + parsed.error().message());
    std::optional<model::JsonObject> arguments;
    if (const auto* object = parsed->as_object()) arguments = *object;
    else if (!parsed->is_null()) return std::unexpected("arguments must be a JSON object, got " + json::dump(*parsed));
    auto result = manager_.call_tool(route->second.first, route->second.second, std::move(arguments), filter_);
    if (!result) return std::unexpected(result.error().to_string());
    auto output = to_output(*result);
    if (output.is_error) return std::unexpected(text(output));
    return output;
}

contracts::Awaitable<std::expected<std::string, std::string>> McpHostTools::call(std::string, std::string tool, std::string args) const {
    co_return co_await loa::runtime::offload([self = *this, tool = std::move(tool), args = std::move(args)] {
        return self.run(tool, args).transform([](const ToolOutput& output) { return text(output); });
    });
}

contracts::Awaitable<std::expected<std::vector<OutputBlock>, std::string>> McpHostTools::call_content(std::string, std::string tool,
                                                                                                     std::string args) const {
    co_return co_await loa::runtime::offload([self = *this, tool = std::move(tool), args = std::move(args)] {
        return self.run(tool, args).transform([](ToolOutput&& output) { return std::move(output.blocks); });
    });
}

} // namespace loa::mcp::host_tools
