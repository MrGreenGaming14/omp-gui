#include "loa/mcp/server.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <variant>

#include "loa/runtime/proc.hpp"
#include "loa/runtime/util.hpp"

#include <unistd.h>

namespace loa::mcp::bridge {

namespace json = loa::runtime::json;
namespace fs = std::filesystem;
using contracts::TextBlock;
using contracts::ToolOutput;
using contracts::ToolSpec;

namespace {

constexpr std::string_view PROVIDER_ID = "loa-omp-bridge";
constexpr std::string_view MODEL_ID = "scripted";
constexpr std::string_view TOKEN_ENV = "LOA_OMP_BRIDGE_TOKEN";
// Set by omp for processes its tools spawn; the bridge's omp is never part of that session.
constexpr std::array<std::string_view, 4> INHERITED_SESSION_ENV = {"PI_SESSION_FILE", "PI_SESSION_ID", "PI_TOOL_CALL_ID", "PI_TERMINAL_OWNER_PID"};
// Tool output replayed in omp's transcript before the bridge starts a fresh omp session.
constexpr std::size_t HISTORY_BUDGET_BYTES = std::size_t{8} << 20;
constexpr std::string_view CALL_PREFIX = "loa-omp-bridge-call ";
constexpr std::string_view DONE_TEXT = "Done.";

std::string join(std::span<const std::string> items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) out += (i ? "," : "") + items[i];
    return out;
}

const std::string* str(const json::Value* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

// `<state_dir>/agent/models.yml`: the scripted provider at `base_url` (JSON, which is YAML).
std::string models_config(std::string_view base_url) {
    json::Value model = json::Object{
        {"id", MODEL_ID},
        {"name", "omp tools bridge (no model)"},
        {"reasoning", false},
        {"input", json::Array{"text"}},
        {"cost", json::Object{{"input", 0}, {"output", 0}, {"cacheRead", 0}, {"cacheWrite", 0}}},
        {"contextWindow", 1'000'000},
        {"maxTokens", 4096},
    };
    json::Value provider = json::Object{{"baseUrl", base_url}, {"apiKey", TOKEN_ENV}, {"api", "openai-completions"}, {"models", json::Array{std::move(model)}}};
    return json::dump(json::Object{{"providers", json::Object{{std::string(PROVIDER_ID), std::move(provider)}}}});
}

std::string bridge_config() {
    return json::dump(json::Object{{"astGrep", json::Object{{"enabled", true}}}, {"tools", json::Object{{"xdev", false}}}});
}

Result<std::vector<ToolSpec>> select_tools(const json::Array& dumped, std::span<const std::string> wanted) {
    std::vector<ToolSpec> out;
    for (const auto& name : wanted) {
        auto found = std::ranges::find_if(dumped, [&](const json::Value& tool) { return str(&tool, "name") && *str(&tool, "name") == name; });
        if (found == dumped.end()) return fail(Errc::io, "unknown tool `" + name + "`");
        const auto* schema = found->find("parameters");
        if (!schema || !schema->is_object()) return fail(Errc::io, "omp reported no schema for `" + name + "`");
        const auto* description = str(&*found, "description");
        out.push_back(ToolSpec{.name = name,
                               .description = description ? *description : std::string(),
                               .input_schema = json::dump(*schema),
                               .destructive = std::ranges::find(MUTATING_TOOLS, name) != MUTATING_TOOLS.end()});
    }
    return out;
}

ToolOutput tool_output(const json::Value* result, bool is_error) {
    ToolOutput out;
    out.is_error = is_error;
    const auto* content = result ? result->find("content") : nullptr;
    if (!content || !content->as_array()) return out;
    for (const auto& block : *content->as_array()) {
        const auto *type = str(&block, "type"), *data = str(&block, "data"), *mime = str(&block, "mimeType");
        if (type && *type == "image" && data && mime)
            if (auto decoded = image(*data, *mime)) {
                out.blocks.push_back(std::move(*decoded));
                continue;
            }
        const auto* text = str(&block, "text");
        out.blocks.emplace_back(TextBlock{text ? *text : json::dump(block)});
    }
    return out;
}

} // namespace

OmpBridgeConfig OmpBridgeConfig::make(fs::path cwd, fs::path state_dir) {
    return {.cwd = std::move(cwd), .state_dir = std::move(state_dir), .tools = {DEFAULT_TOOLS.begin(), DEFAULT_TOOLS.end()}};
}

std::expected<OmpBridgeConfig, std::string> OmpBridgeConfig::parse(std::span<const std::string> args) {
    std::optional<fs::path> state, cwd, program;
    std::optional<std::vector<std::string>> tools;
    std::vector<fs::path> overlays;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        const std::string& flag = args[i];
        if (i + 1 >= args.size()) return std::unexpected(flag + " needs a value");
        const std::string& value = args[i + 1];
        if (flag == "--state-dir") state = value;
        else if (flag == "--cwd") cwd = value;
        else if (flag == "--omp") program = value;
        else if (flag == "--config") overlays.emplace_back(value);
        else if (flag == "--tools") {
            tools.emplace();
            for (std::size_t start = 0;;) {
                const auto comma = value.find(',', start);
                tools->push_back(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        } else return std::unexpected("unknown argument `" + flag + "`");
    }
    if (!cwd) {
        std::error_code ec;
        cwd = fs::current_path(ec);
        if (ec) return std::unexpected(ec.message());
    }
    if (!state) return std::unexpected(std::string("--state-dir is required"));
    auto config = make(std::move(*cwd), std::move(*state));
    if (program) config.program = std::move(*program);
    if (tools) config.tools = std::move(*tools);
    config.config_overlays = std::move(overlays);
    return config;
}

std::vector<std::string> OmpBridgeConfig::args() const {
    std::vector<std::string> out = {"--state-dir", state_dir.string(), "--cwd", cwd.string(), "--omp", program.string(), "--tools", join(tools)};
    for (const auto& overlay : config_overlays) out.insert(out.end(), {"--config", overlay.string()});
    return out;
}

contracts::McpServerSpec OmpBridgeConfig::session_spec(const fs::path& program, std::span<const std::string_view> prefix) const {
    contracts::McpStdio stdio{program.string(), {prefix.begin(), prefix.end()}, {}};
    std::ranges::move(args(), std::back_inserter(stdio.args));
    for (const auto& [key, value] : env) stdio.env.emplace(key, value);
    return contracts::McpServerSpec{std::string(SERVER_NAME), std::move(stdio)};
}

// ---- the scripted provider ----

namespace {

struct CallMarker {
    std::string id, tool;
    json::Object arguments;
};

// serde's derived struct decoding of a marker: an object with every field, or a sequence of them in order.
std::optional<CallMarker> marker(std::string_view text) {
    if (!text.starts_with(CALL_PREFIX)) return std::nullopt;
    auto value = json::parse(text.substr(CALL_PREFIX.size()));
    if (!value) return std::nullopt;
    const json::Value* fields[3] = {value->find("id"), value->find("tool"), value->find("arguments")};
    if (const auto* array = value->as_array(); array && array->size() == 3)
        for (std::size_t i = 0; i < 3; ++i) fields[i] = &(*array)[i];
    else if (!value->is_object()) return std::nullopt;
    if (!fields[0] || !fields[0]->as_string() || !fields[1] || !fields[1]->as_string() || !fields[2] || !fields[2]->as_object())
        return std::nullopt;
    return CallMarker{*fields[0]->as_string(), *fields[1]->as_string(), *fields[2]->as_object()};
}

// The call marker in a user message, if it carries one.
std::optional<CallMarker> requested_call(const json::Value& message) {
    const auto* role = str(&message, "role");
    const auto* content = message.find("content");
    if (!role || *role != "user" || !content) return std::nullopt;
    if (const auto* text = content->as_string()) return marker(*text);
    if (const auto* parts = content->as_array())
        for (const auto& part : *parts)
            if (const auto* text = str(&part, "text"))
                if (auto found = marker(*text)) return found;
    return std::nullopt;
}

} // namespace

std::string call_prompt(std::string_view id, std::string_view tool, json::Object arguments) {
    return std::string(CALL_PREFIX) + json::dump(json::Object{{"id", id}, {"tool", tool}, {"arguments", std::move(arguments)}});
}

std::optional<std::string> completion(std::string_view body) {
    auto request = json::parse(body);
    if (!request) return std::nullopt;
    const auto* model_field = str(&*request, "model");
    std::optional<CallMarker> call;
    if (const auto* messages = request->find("tools") ? request->find("messages") : nullptr; messages && messages->as_array() && !messages->as_array()->empty())
        call = requested_call(messages->as_array()->back());
    json::Value delta = json::Object{{"role", "assistant"}, {"content", DONE_TEXT}};
    if (call) {
        json::Value function = json::Object{{"name", call->tool}, {"arguments", json::dump(json::Value(std::move(call->arguments)))}};
        json::Value sent = json::Object{{"index", 0}, {"id", call->id}, {"type", "function"}, {"function", std::move(function)}};
        delta = json::Object{{"role", "assistant"}, {"tool_calls", json::Array{std::move(sent)}}};
    }
    std::string out;
    for (auto& choice : {json::Value(json::Object{{"index", 0}, {"delta", delta}, {"finish_reason", nullptr}}),
                         json::Value(json::Object{{"index", 0}, {"delta", json::Object{}}, {"finish_reason", call ? "tool_calls" : "stop"}})}) {
        json::Value chunk = json::Object{{"id", "loa-omp-bridge"}, {"object", "chat.completion.chunk"}, {"created", 0},
                                         {"model", model_field ? *model_field : "scripted"}, {"choices", json::Array{choice}}};
        out += "data: " + json::dump(chunk) + "\n\n";
    }
    return out + "data: [DONE]\n\n";
}

namespace {

// The loopback OpenAI-compatible endpoint on 127.0.0.1; requests must carry `Bearer <token>`.
Result<std::unique_ptr<HttpServer>> start_provider(std::string_view token) {
    return HttpServer::start("127.0.0.1", 0, [expected = "Bearer " + std::string(token)](const HttpRequest& request) {
        const auto* auth = request.header("Authorization");
        if (!auth || *auth != expected) return HttpResponse{.status = 401};
        if (request.method != "POST" || !request.path.ends_with("/chat/completions")) return HttpResponse{.status = 404};
        auto stream = completion(request.body);
        if (!stream) return HttpResponse{.status = 400};
        return HttpResponse{.headers = {{"Cache-Control", "no-cache"}}, .body = std::move(*stream), .content_type = "text/event-stream"};
    });
}

} // namespace

// ---- the executor ----

namespace {

Result<> write_file(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    if (!out) return fail(Errc::io, "cannot write " + path.string());
    return {};
}

// `rpc_chunk` frames joined back into the frame they split; none while a sequence is incomplete
// or after a broken one.
class Chunks {
  public:
    std::optional<json::Value> push(const json::Value& frame) {
        const auto* id = str(&frame, "chunkId");
        const auto* data = str(&frame, "data");
        const auto index = frame.find("index") ? frame.find("index")->as_u64() : std::nullopt;
        const auto count = frame.find("count") ? frame.find("count")->as_u64() : std::nullopt;
        auto decoded = data ? base64_decode(*data) : std::nullopt;
        if (!id || !index || !count || !decoded || (*index == 0 ? false : *id != id_ || *index != next_)) return drop();
        if (*index == 0) {
            id_ = *id;
            bytes_.clear();
        }
        bytes_ += *decoded;
        next_ = *index + 1;
        if (next_ < *count) return std::nullopt;
        auto parsed = json::parse(bytes_);
        drop();
        return parsed ? std::optional(std::move(*parsed)) : std::nullopt;
    }

  private:
    std::optional<json::Value> drop() {
        id_.clear();
        bytes_.clear();
        next_ = 0;
        return std::nullopt;
    }
    std::string id_, bytes_;
    std::uint64_t next_ = 0;
};

} // namespace

// omp in RPC mode: commands written to stdin, frames read off stdout by a reader thread.
struct OmpExecutor::Impl {
    runtime::Process proc;
    std::unique_ptr<HttpServer> provider;
    std::mutex mutex;
    std::condition_variable arrived;
    std::deque<json::Value> frames;
    bool closed = false;
    std::string stderr_text;
    std::thread out_reader, err_reader;
    std::mutex call_lock; // one call at a time
    std::uint64_t ids = 0, calls = 0;
    std::size_t history_bytes = 0;

    Impl(runtime::Process process, std::unique_ptr<HttpServer> server) : proc(std::move(process)), provider(std::move(server)) {
        out_reader = std::thread([this] {
            std::string buffer;
            std::array<char, 64 * 1024> chunk{};
            Chunks chunks;
            for (;;) {
                auto n = proc.read_out(chunk);
                if (!n || *n == 0) break;
                buffer.append(chunk.data(), *n);
                std::size_t start = 0;
                for (auto end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n', start)) {
                    auto frame = json::parse(std::string_view(buffer).substr(start, end - start));
                    start = end + 1;
                    if (!frame) continue;
                    const auto* type = str(&*frame, "type");
                    auto whole = type && *type == "rpc_chunk" ? chunks.push(*frame) : std::optional(std::move(*frame));
                    if (!whole) continue;
                    std::scoped_lock lock(mutex);
                    frames.push_back(std::move(*whole));
                    arrived.notify_all();
                }
                buffer.erase(0, start);
            }
            std::scoped_lock lock(mutex);
            closed = true;
            arrived.notify_all();
        });
        err_reader = std::thread([this] {
            std::array<char, 4096> chunk{};
            for (;;) {
                auto n = proc.read_err(chunk);
                if (!n || *n == 0) break;
                std::scoped_lock lock(mutex);
                stderr_text.append(chunk.data(), *n);
                if (stderr_text.size() > 16384) stderr_text.erase(0, stderr_text.size() - 16384);
            }
        });
    }

    ~Impl() {
        proc.kill_tree();
        if (out_reader.joinable()) out_reader.join();
        if (err_reader.joinable()) err_reader.join();
    }

    // The next frame; an error once omp has exited and every frame was read.
    Result<json::Value> next() {
        std::unique_lock lock(mutex);
        arrived.wait(lock, [&] { return closed || !frames.empty(); });
        if (frames.empty()) return fail(Errc::io, stderr_text.empty() ? "omp exited" : "omp exited: " + stderr_text);
        auto frame = std::move(frames.front());
        frames.pop_front();
        return frame;
    }

    // Writes command `type`; its id.
    Result<std::string> send(std::string_view type, json::Object fields = {}) {
        std::string id = "loa-omp-bridge-" + std::to_string(++ids);
        fields.insert(fields.begin(), {{"type", type}, {"id", id}});
        auto written = proc.write(json::dump(json::Value(std::move(fields))) + "\n");
        if (!written) return std::unexpected(written.error());
        return id;
    }

    // The `data` of a response to `id`; an error response fails with omp's message.
    static std::optional<Result<json::Value>> response_to(const json::Value& frame, std::string_view id) {
        const auto* type = str(&frame, "type");
        const auto* of = str(&frame, "id");
        if (!type || *type != "response" || !of || *of != id) return std::nullopt;
        const auto* success = frame.find("success");
        if (success && success->as_bool() && *success->as_bool()) {
            const auto* data = frame.find("data");
            return Result<json::Value>(data ? *data : json::Value{});
        }
        const auto* error = str(&frame, "error");
        return Result<json::Value>(fail(Errc::io, error ? *error : "omp rejected the command"));
    }

    // Sends `type` and waits for its response, skipping other frames.
    Result<json::Value> request(std::string_view type, json::Object fields = {}) {
        auto id = send(type, std::move(fields));
        if (!id) return std::unexpected(id.error());
        for (;;) {
            auto frame = next();
            if (!frame) return std::unexpected(frame.error());
            if (auto answer = response_to(*frame, *id)) return std::move(*answer);
        }
    }

    // Runs one tool through a prompt the provider answers with that call.
    Result<ToolOutput> run(const std::string& name, json::Object arguments);
};

namespace {

struct Launched {
    std::unique_ptr<OmpExecutor::Impl> impl;
    json::Array dumped;
};

// Starts omp against the provider and reads `get_state`'s `dumpTools`; `tools` limits omp to those.
Result<Launched> launch(const OmpBridgeConfig& config, const std::optional<std::vector<std::string>>& tools) {
    const std::string token = runtime::text::random_hex(16);
    auto provider = start_provider(token);
    if (!provider) return std::unexpected(provider.error());
    const fs::path agent_dir = config.state_dir / "agent";
    std::error_code ec;
    fs::create_directories(agent_dir, ec);
    if (ec) return fail(Errc::io, ec.message());
    const fs::path overlay = config.state_dir / "bridge-config.yml";
    for (auto written : {write_file(agent_dir / "models.yml", models_config("http://127.0.0.1:" + std::to_string((*provider)->port()) + "/v1")), write_file(overlay, bridge_config())})
        if (!written) return std::unexpected(written.error());

    runtime::ProcSpec spec{.program = config.program,
                           .args = {"--mode", "rpc", "--no-ui", "--no-session", "--no-extensions", "--no-skills", "--no-rules",
                                    "--no-context-files", "--no-title", "--offline", "--auto-approve", "--model",
                                    std::string(PROVIDER_ID) + "/" + std::string(MODEL_ID), "--config", overlay.string()},
                           .env = {{"PI_CODING_AGENT_DIR", agent_dir.string()}, {std::string(TOKEN_ENV), token}},
                           .cwd = config.cwd,
                           .in = runtime::Stdio::pipe};
    for (const auto& extra : config.config_overlays) spec.args.insert(spec.args.end(), {"--config", extra.string()});
    if (tools) spec.args.insert(spec.args.end(), {"--tools", join(*tools)});
    spec.env.insert(spec.env.end(), config.env.begin(), config.env.end());
    for (auto name : INHERITED_SESSION_ENV) spec.env_remove.emplace_back(name);
    auto process = runtime::Process::spawn(spec);
    if (!process) return fail(Errc::io, "starting omp: " + process.error().msg);
    auto impl = std::make_unique<OmpExecutor::Impl>(std::move(*process), std::move(*provider));
    auto state = impl->request("get_state");
    if (!state) return std::unexpected(state.error());
    const auto* dump = state->find("dumpTools");
    if (!dump || !dump->as_array()) return fail(Errc::io, "get_state has no dumpTools");
    auto dumped = *dump->as_array();
    return Launched{std::move(impl), std::move(dumped)};
}

} // namespace

Result<ToolOutput> OmpExecutor::Impl::run(const std::string& name, json::Object arguments) {
    std::scoped_lock serial(call_lock);
    if (history_bytes > HISTORY_BUDGET_BYTES) {
        if (auto fresh = request("new_session"); !fresh) return std::unexpected(fresh.error());
        history_bytes = 0;
    }
    const std::string call_id = "loa-omp-bridge-call-" + std::to_string(++calls);
    auto id = send("prompt", {{"message", call_prompt(call_id, name, std::move(arguments))}});
    if (!id) return std::unexpected(id.error());

    std::optional<ToolOutput> output;
    std::optional<std::string> rejection;
    auto not_run = [&](const std::string& reason) { return fail(Errc::io, "omp ended the turn without running `" + name + "`: " + reason); };
    for (;;) {
        auto frame = next();
        if (!frame) return std::unexpected(frame.error());
        if (auto ack = response_to(*frame, *id)) {
            if (!*ack) rejection = ack->error().msg;
            else if (const auto* invoked = (*ack)->find("agentInvoked"); invoked && invoked->as_bool() && !*invoked->as_bool()) {
                if (output) return std::move(*output);
                return not_run("omp handled the prompt without an agent turn");
            }
            continue;
        }
        const auto* type = str(&*frame, "type");
        if (!type) continue;
        if (const auto* tool_call = str(&*frame, "toolCallId"); *type == "tool_execution_end" && tool_call && *tool_call == call_id) {
            const auto* is_error = frame->find("isError");
            output = tool_output(frame->find("result"), is_error && is_error->as_bool() && *is_error->as_bool());
            for (const auto& block : output->blocks) {
                const auto* text = std::get_if<TextBlock>(&block);
                history_bytes += text ? text->text.size() : std::get<contracts::ImageBlock>(block).data.size();
            }
        } else if (const auto* of = str(&*frame, "id"); *type == "prompt_result" && of && *of == *id) {
            if (output) return std::move(*output);
            if (rejection) return fail(Errc::io, *rejection);
            const auto* status = str(&*frame, "status");
            const auto* error = frame->find("error");
            const auto* message = str(error, "message");
            const std::string why = "turn " + (status ? *status : std::string("ended"));
            return not_run(message ? why + ": " + *message : why);
        }
    }
}

OmpExecutor::OmpExecutor(std::unique_ptr<Impl> impl, std::vector<ToolSpec> tools) : impl_(std::move(impl)), tools_(std::move(tools)) {}
OmpExecutor::~OmpExecutor() = default;

Result<std::shared_ptr<OmpExecutor>> OmpExecutor::start(OmpBridgeConfig config) {
    auto tools = config.tools;
    auto launched = launch(config, tools);
    if (!launched) return std::unexpected(std::move(launched).error());
    auto selected = select_tools(launched->dumped, tools);
    if (!selected) return std::unexpected(std::move(selected).error());
    return std::make_shared<OmpExecutor>(std::move(launched->impl), std::move(*selected));
}

std::vector<ToolSpec> OmpExecutor::tools() {
    auto out = tools_;
    for (auto& spec : out)
        spec.run = [self = shared_from_this(), name = spec.name](const contracts::CallCtx&, const json::Value& args) -> Result<ToolOutput> {
            if (!args.as_object()) return fail(Errc::invalid_argument, "arguments must be a JSON object");
            return self->call(name, *args.as_object());
        };
    return out;
}

Result<ToolOutput> OmpExecutor::call(const std::string& name, json::Object arguments) { return impl_->run(name, std::move(arguments)); }

Result<std::vector<ToolSpec>> list_omp_tools(OmpBridgeConfig config) {
    auto launched = launch(config, std::nullopt);
    if (!launched) return std::unexpected(std::move(launched).error());
    std::vector<std::string> names;
    for (const auto& tool : launched->dumped)
        if (const auto* name = str(&tool, "name")) names.push_back(*name);
    return select_tools(launched->dumped, names);
}

int run_cli(std::span<const std::string> args) {
    auto config = OmpBridgeConfig::parse(args);
    if (!config) {
        std::cerr << config.error() << "\n" << USAGE << "\n";
        return 2;
    }
    auto executor = OmpExecutor::start(std::move(*config));
    Result<> served = executor ? ToolSetMcp((*executor)->tools(), SERVER_NAME).with_instructions(INSTRUCTIONS).serve(STDIN_FILENO, STDOUT_FILENO)
                                   : Result<>(std::unexpected(executor.error()));
    if (!served) {
        std::cerr << "loa omp-bridge: " << served.error().msg << "\n";
        return 1;
    }
    return 0;
}

} // namespace loa::mcp::bridge
