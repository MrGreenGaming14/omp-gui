// omp: `omp --mode rpc-ui` with its typed-frame envelope (chunked frames, protocol negotiation,
// host tool callbacks), oneshot summaries, the provider account and config validation.

#include <condition_variable>
#include <fstream>

#include "../engine/account.hpp"
#include "loa/core/base64.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/text.hpp"
#include "loa/runtime/text_utf8.hpp"
#include "loa/settings/models.hpp"
#include "mapper.hpp"
#include "native.hpp"

namespace loa::harness::omp {

namespace fs = std::filesystem;
namespace json = runtime::json;
using json::Object;
using kit::jx::str_at;

namespace {

constexpr std::string_view HARNESS = "omp";

// `provider/id` of an omp `ModelInfo`.
std::optional<std::string> selector(const Json* model) {
    auto provider = str_at(model, "provider"), id = str_at(model, "id");
    if (!provider || !id) return std::nullopt;
    return std::string(*provider) + "/" + std::string(*id);
}
constexpr std::uint32_t MIN_PROTOCOL = 1, MAX_PROTOCOL = 2;
constexpr std::string_view APPROVAL_MODES[] = {"always-ask", "always-ask-cached", "write", "yolo"};
// omp's default-on built-in tools; host tools are independent of this list.
constexpr std::string_view DEFAULT_TOOLS[] = {"read", "edit", "write", "bash",       "grep", "glob",   "find",     "eval",
                                              "task", "wait", "todo",  "ask", "web_search", "lsp", "ast_edit", "debug"};
// `--config` overlay that turns omp's memory off (quoted: YAML 1.1 reads a bare `off` as false).
constexpr std::string_view MEMORY_OFF = "memory:\n  backend: \"off\"\n";
constexpr auto RENAME_ACK = std::chrono::seconds(30);

fs::path state_dir() { return runtime::fs::data_dir("loa").value_or(fs::temp_directory_path()) / "omp"; }

Result<fs::path> state_file(std::string_view name, std::string_view content) {
    const auto dir = state_dir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    const auto path = dir / std::string(name);
    // Don't replace a file another omp may be reading when its bytes already match.
    if (auto existing = runtime::fs::read_optional(path); existing && *existing == content) return path;
    LOA_CHECK(runtime::fs::write_atomic(path, content));
    return path;
}

std::string file_safe(std::string_view id) {
    std::string safe;
    for (unsigned char c : id) safe += std::isalnum(c) || c == '-' ? static_cast<char>(c) : '_';
    return safe.empty() ? "session" : safe;
}

std::string tools_arg(const std::vector<std::string_view>& tools) {
    if (tools.empty()) return "--no-tools";
    std::string arg = "--tools=";
    for (auto tool : tools) arg += (arg.size() > 8 ? "," : "") + std::string(tool);
    return arg;
}

Result<runtime::ProcSpec> spawn_spec(const contracts::SessionConfig& c, std::optional<std::string> resume) {
    runtime::ProcSpec spec{.program = c.executable.value_or("omp"), .args = {"--mode", "rpc-ui"},
                           .env = {c.env.begin(), c.env.end()}, .cwd = c.cwd};
    auto arg = [&](std::string a, std::string b) {
        spec.args.push_back(std::move(a));
        spec.args.push_back(std::move(b));
    };
    LOA_BIND(overlay, state_file("memory-off.yml", MEMORY_OFF));
    arg("--config", overlay->string());
    std::string prompt;
    for (const auto* part : {&c.context, &c.instructions})
        if (*part && !kit::trim(**part).empty()) prompt += (prompt.empty() ? "" : "\n\n") + **part;
    if (!prompt.empty()) {
        LOA_BIND(file, state_file("context-" + file_safe(c.session_id) + ".md", prompt));
        arg("--append-system-prompt", file->string());
    }
    arg("--approval-mode", c.approval_mode.value_or(std::string(APPROVAL_MODES[0])));
    if (c.model) arg("--model", *c.model);
    if (resume) arg("--resume", *resume);
    if (!c.disabled_tools.empty()) {
        std::vector<std::string_view> tools;
        for (auto tool : DEFAULT_TOOLS)
            if (std::ranges::find(c.disabled_tools, tool) == c.disabled_tools.end()) tools.push_back(tool);
        spec.args.push_back(tools_arg(tools));
    }
    return spec;
}

// Decodes standard base64 with canonical padding, appending to `out`; false on bad input.
bool base64_decode(std::string_view text, std::string& out) {
    if (text.size() % 4 != 0) return false;
    static constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto value = [&](char c) { const auto pos = alphabet.find(c); return pos == std::string_view::npos ? -1 : static_cast<int>(pos); };
    for (std::size_t i = 0; i < text.size(); i += 4) {
        const int a = value(text[i]), b = value(text[i + 1]);
        const bool pad2 = text[i + 2] == '=', pad3 = text[i + 3] == '=';
        const int c = pad2 ? 0 : value(text[i + 2]), d = pad3 ? 0 : value(text[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) || ((pad2 || pad3) && i + 4 != text.size()) ||
            (pad2 && (b & 0x0f)) || (pad3 && !pad2 && (c & 0x03)))
            return false;
        out.push_back(static_cast<char>((a << 2) | (b >> 4)));
        if (!pad2) out.push_back(static_cast<char>((b << 4) | (c >> 2)));
        if (!pad3) out.push_back(static_cast<char>((c << 6) | d));
    }
    return true;
}

// Reassembles one `rpc_chunk` sequence at a time (protocol v2): no interleaving, no gaps, the
// declared length, and at most `max` bytes (`maxReassembledFrameBytes`).
struct Chunks {
    std::uint64_t max = 64ull * 1024 * 1024;
    std::optional<std::string> id;
    std::uint64_t count = 0, next = 0, length = 0;
    std::string bytes;

    std::optional<std::string> interrupt() {
        if (!id) return std::nullopt;
        return "chunk sequence `" + *std::exchange(id, std::nullopt) + "` was interrupted by another frame";
    }
    // The whole frame once its last chunk arrived; an error drops the sequence.
    std::expected<std::optional<std::string>, std::string> push(const Json& c) {
        const auto cid = str_at(&c, "chunkId"), data = str_at(&c, "data");
        const auto num = [&](std::string_view k) { const Json* v = c.find(k); return v ? v->as_u64() : std::nullopt; };
        const auto index = num("index"), n = num("count"), len = num("byteLength");
        const auto drop = [&](std::string why) { id.reset(); return std::unexpected(std::move(why)); };
        if (!cid || !data || !index || !n || !len) return drop("bad chunk");
        if (!id) {
            if (*index != 0 || *n == 0) return drop("chunk " + std::to_string(*index) + " of `" + std::string(*cid) + "` arrived out of order");
            if (*len > max) return drop("chunk sequence declares " + std::to_string(*len) + " bytes, over the reassembly limit");
            id = std::string(*cid), count = *n, next = 0, length = *len, bytes.clear();
        } else if (*id != *cid || next != *index || count != *n || length != *len) {
            return drop("chunk " + std::to_string(*index) + " of `" + std::string(*cid) + "` arrived out of order");
        }
        // Bound the decoded size before decoding.
        if (data->size() / 4 > (length - bytes.size()) / 3 + 1 || !base64_decode(*data, bytes) || bytes.size() > length ||
            (next + 1 == count && bytes.size() != length))
            return drop("chunk sequence `" + *id + "` doesn't decode to its declared " + std::to_string(length) + " bytes");
        if (++next < count) return std::optional<std::string>();
        id.reset();
        return std::optional(std::move(bytes));
    }
};

// What the reader thread learns before `open` may look: the `ready` frame and chunk state.
struct Wire {
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<Json> ready;
    Chunks chunks;
};

Framing framing(const std::shared_ptr<Wire>& wire) {
    Framing f;
    f.request = [](const Json& id, std::string_view method, Json params) {
        if (!params.is_object()) params = Object{};
        if (!params.find("type")) params.set("type", method);
        params.set("id", "c" + kit::id_key(id));
        return params;
    };
    f.response = [](const Json& msg) -> std::optional<std::pair<std::string, Result<Json>>> {
        auto id = str_at(&msg, "id");
        if (str_at(&msg, "type") != "response" || !id || !id->starts_with('c')) return std::nullopt;
        const Json* ok = msg.find("success");
        if (ok && ok->as_bool() && *ok->as_bool()) {
            const Json* data = msg.find("data");
            return std::pair{std::string(id->substr(1)), Result<Json>(data && !data->is_null() ? *data : Json(Object{}))};
        }
        return std::pair{std::string(id->substr(1)),
                         fail(Errc::rejected, std::string(str_at(&msg, "command").value_or("command")) + ": " +
                                                  std::string(str_at(&msg, "error").value_or("failed")))};
    };
    f.unwrap = [wire](Json msg) -> std::optional<Json> {
        std::unique_lock lock(wire->mutex);
        const auto kind = str_at(&msg, "type").value_or("");
        if (kind == "rpc_chunk") {
            auto bytes = wire->chunks.push(msg);
            if (!bytes || !*bytes) {
                if (!bytes) runtime::log::warn("loa::harness", "dropped a chunk sequence: " + bytes.error());
                return std::nullopt;
            }
            auto frame = json::parse(**bytes);
            if (!frame || str_at(&*frame, "type") == "rpc_chunk") return std::nullopt;
            msg = std::move(*frame);
        } else if (auto err = wire->chunks.interrupt()) {
            runtime::log::warn("loa::harness", "dropped an interrupted chunk sequence: " + *err);
        }
        if (str_at(&msg, "type") == "ready") {
            if (const Json* bytes = msg.find("maxReassembledFrameBytes"); bytes && bytes->as_u64())
                wire->chunks.max = *bytes->as_u64();
            wire->ready = msg;
            wire->cv.notify_all();
            return std::nullopt;
        }
        return msg;
    };
    return f;
}

// Waits for `ready` and settles the protocol version.
Result<> handshake(Engine& e, Wire& wire) {
    std::unique_lock lock(wire.mutex);
    if (!wire.cv.wait_for(lock, std::chrono::seconds(60), [&] { return wire.ready.has_value(); }))
        return fail(Errc::timeout, "omp didn't report ready within 60s");
    // Servers that predate negotiation speak v1 only.
    std::uint64_t chosen = 0;
    std::vector<std::uint64_t> offered;
    if (const Json* list = wire.ready->find("supportedProtocolVersions"); list && list->as_array())
        for (const auto& v : *list->as_array())
            if (v.as_u64()) offered.push_back(*v.as_u64());
    if (offered.empty()) offered.push_back(wire.ready->find("protocolVersion") ? wire.ready->find("protocolVersion")->as_u64().value_or(1) : 1);
    for (auto v : offered)
        if (v >= MIN_PROTOCOL && v <= MAX_PROTOCOL) chosen = std::max(chosen, v);
    lock.unlock();
    if (!chosen) return fail(Errc::unsupported, "omp offers no RPC protocol in 1..=2");
    if (chosen >= 2) LOA_CHECK(e.request("negotiate_protocol", Object{{"protocolVersion", chosen}}));
    return {};
}

// Command `type` with `fields` (the framing adds `type` and `id`); the response's `data`.
Result<Json> command(Engine& e, std::string_view type, Object fields = {}) { return e.request(type, Json(std::move(fields))); }

struct State {
    std::shared_ptr<Wire> wire = std::make_shared<Wire>();
    std::optional<Mapper> mapper;
    std::uint64_t next = 1;
    std::map<std::string, std::pair<std::uint64_t, std::string>> transcripts; // subagent id -> next byte, records
};

void apply(Engine& e, State& s, Input input) {
    auto replies = s.mapper->apply(std::move(input), e.writer());
    if (!replies) return runtime::log::warn("omp", "couldn't record omp's activity: " + replies.error().msg);
    for (const auto& reply : *replies) (void)e.write(reply.response);
    if (s.mapper->take_rename()) {
        // omp titles the session once a turn completed; the mapper hides the command's output.
        e.spawn([&e, &s] {
            auto ack = e.request("prompt", Object{{"message", RENAME}}, RENAME_ACK);
            if (!ack) e.locked([&] { s.mapper->rename_failed(); });
        });
    }
}

void host_tool(Engine& e, const Json& frame) {
    const auto id = std::string(str_at(&frame, "id").value_or(""));
    const auto tool = str_at(&frame, "toolName");
    Json args = frame.find("arguments") ? *frame.find("arguments") : Json();
    e.spawn([&e, id, tool = tool && str_at(&frame, "toolCallId") ? std::optional(std::string(*tool)) : std::nullopt, args = std::move(args)] {
        auto r = tool ? kit::host_tool(e, *tool, json::dump(args)) : fail(Errc::protocol, "invalid host tool call");
        json::Array content;
        if (!r) content.emplace_back(Object{{"type", "text"}, {"text", r.error().msg}});
        else
            for (auto& block : r->blocks) {
                if (auto* text = std::get_if<contracts::TextBlock>(&block)) content.emplace_back(Object{{"type", "text"}, {"text", text->text}});
                else if (auto* img = std::get_if<contracts::ImageBlock>(&block))
                    content.emplace_back(Object{{"type", "image"},
                                                {"data", core::base64::encode({reinterpret_cast<const std::uint8_t*>(img->data.data()), img->data.size()})},
                                                {"mimeType", img->mime}});
            }
        Json out = Object{{"type", "host_tool_result"}, {"id", id}, {"result", Object{{"content", std::move(content)}}}};
        if (!r) out.set("isError", true);
        (void)e.write(out);
    });
}

Result<> open(Engine& e, State& s, contracts::Mode mode, const core::Dom& dom) {
    const auto& config = e.config();
    LOA_CHECK(handshake(e, *s.wire));
    LOA_CHECK(command(e, "set_event_filter", {{"events", Json()}, {"messageUpdates", "delta"}}));
    LOA_CHECK(command(e, "set_subagent_subscription", {{"level", "events"}}));
    LOA_CHECK(command(e, "set_ask_dialog", {{"enabled", true}}));
    if (!config.host_tools.empty()) {
        json::Array tools;
        for (const auto& tool : config.host_tools) {
            LOA_BIND(schema, json::parse(tool.input_schema));
            tools.emplace_back(Object{{"name", tool.name}, {"description", tool.description}, {"parameters", std::move(*schema)}, {"loadMode", "essential"}});
        }
        LOA_CHECK(command(e, "set_host_tools", {{"tools", std::move(tools)}}));
    }
    if (mode == contracts::Mode::fork) {
        LOA_BIND(forked, command(e, "fork"));
        if (const Json* c = forked->find("cancelled"); c && c->as_bool() && *c->as_bool()) return kit::protocol("omp cancelled the fork");
    }
    LOA_BIND(state, command(e, "get_state"));
    const auto w = e.writer();
    core::NodeId root;
    if (mode == contracts::Mode::start) {
        LOA_BIND(r, kit::insert_root(w, HARNESS, config));
        root = *r;
    } else {
        root = dom.root()->id;
    }
    if (auto id = str_at(&*state, "sessionId"); id && !id->empty()) LOA_CHECK(w.set(root, core::attr::NATIVE_ID, std::string(*id)));
    if (auto file = str_at(&*state, "sessionFile")) LOA_CHECK(w.set(root, native::X_SESSION_FILE, std::string(*file)));
    if (auto model = selector(state->find("model"))) LOA_CHECK(w.set(root, core::attr::MODEL, *model));
    const auto title = mode == contracts::Mode::start ? std::nullopt : dom.root()->str_attr(core::attr::TITLE);
    s.mapper.emplace(root);
    s.mapper->titled((title && !title->empty()) || config.named);
    return {};
}

Result<> prompt(Engine& e, State& s, const contracts::Prompt& p) {
    json::Array images;
    for (const auto& a : p.attachments) {
        if (!a.mime || !a.mime->starts_with("image/")) continue;
        auto encoded = kit::read_base64(a.path);
        if (!encoded) return fail(Errc::io, "reading " + a.path.string());
        images.emplace_back(Object{{"type", "image"}, {"data", std::move(*encoded)}, {"mimeType", *a.mime}});
    }
    const std::string id = "p" + std::to_string(s.next++);
    apply(e, s, Sent{id, p});
    Json frame = Object{{"message", p.text}};
    if (!images.empty()) frame.set("images", std::move(images));
    frame.set("streamingBehavior", "followUp");
    frame.set("id", id);
    auto ack = e.request("prompt", std::move(frame));
    if (!ack) {
        s.mapper->withdraw(id);
        return std::unexpected(ack.error());
    }
    // `agentInvoked: false`: no `prompt_result` follows.
    if (const Json* invoked = ack->find("agentInvoked"); invoked && invoked->as_bool() && !*invoked->as_bool())
        apply(e, s, InputFrame{Object{{"type", "prompt_result"}, {"id", id}, {"agentInvoked", false}, {"status", "completed"}, {"sessionSettled", true}}});
    return {};
}

Result<> message_subagent(Engine& e, const contracts::SubagentSend& c) {
    if (kit::trim(c.text).empty()) return kit::protocol("empty message");
    auto result = command(e, "steer_subagent", {{"subagentId", c.id}, {"message", c.text}});
    std::string error;
    if (result) {
        const Json* ok = result->find("success");
        if (!ok || !ok->as_bool() || *ok->as_bool()) return {};
        error = std::string(str_at(&*result, "error").value_or("steer_subagent failed"));
    } else {
        error = result.error().msg;
    }
    if (error.find("Subagent not running: " + c.id) != std::string::npos)
        return fail(Errc::not_addressable, c.id + " has finished, so omp no longer accepts messages for it");
    constexpr std::string_view refused = "Subagent refused the message: ";
    if (auto at = error.find(refused); at != std::string::npos)
        return fail(Errc::rejected, c.id + " refused the message: " + error.substr(at + refused.size()));
    return kit::protocol(std::move(error));
}

Result<> send(Engine& e, State& s, const contracts::Command& cmd) {
    const auto w = e.writer();
    return std::visit(
        [&](const auto& c) -> Result<> {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, contracts::Prompt>) return prompt(e, s, c);
            else if constexpr (std::is_same_v<T, contracts::Interrupt>) {
                if (s.mapper->state() == contracts::SessionState::Idle) return {};
                return command(e, "abort_and_restore_queue").transform([](auto&&) {});
            } else if constexpr (std::is_same_v<T, contracts::Answer>) {
                LOA_BIND(reply, s.mapper->answer(c.decision, c, w));
                if (!*reply) return {};
                LOA_CHECK(e.write((*reply)->response));
                if ((*reply)->steer) LOA_CHECK(command(e, "steer", {{"message", *(*reply)->steer}}));
                return {};
            } else if constexpr (std::is_same_v<T, contracts::SetModel>) {
                if (c.role) return kit::unsupported(HARNESS, "model role updates over RPC");
                auto parts = kit::split_model(c.model);
                if (!parts || parts->first.empty() || parts->second.empty())
                    return kit::protocol("model `" + c.model + "` isn't a provider/model selector");
                LOA_BIND(info, command(e, "set_model", {{"provider", parts->first}, {"modelId", parts->second}}));
                auto model = selector(&*info);
                if (!model) return kit::protocol("omp answered set_model without a model");
                return w.set(s.mapper->session(), core::attr::MODEL, *model);
            } else if constexpr (std::is_same_v<T, contracts::SetEffort>) {
                LOA_CHECK(command(e, "set_thinking_level", {{"level", c.effort}}));
                return w.set(s.mapper->session(), core::attr::EFFORT, c.effort);
            } else if constexpr (std::is_same_v<T, contracts::Compact>) {
                Object fields;
                if (c.instructions) fields.emplace_back("customInstructions", *c.instructions);
                return command(e, "compact", std::move(fields)).transform([](auto&&) {});
            } else if constexpr (std::is_same_v<T, contracts::SubagentSend>) {
                return message_subagent(e, c);
            } else {
                return kit::unsupported(HARNESS, "set_mode");
            }
        },
        cmd);
}

Result<std::vector<contracts::HarnessModel>> models(Engine& e) {
    LOA_BIND(raw, command(e, "get_available_models"));
    std::vector<contracts::HarnessModel> out;
    if (const Json* list = raw->find("models"); list && list->as_array())
        for (const auto& m : *list->as_array()) {
            auto id = selector(&m);
            if (!id) continue;
            auto name = str_at(&m, "name").value_or("");
            contracts::HarnessModel model{*id, std::string(name.empty() ? str_at(&m, "id").value_or("") : name),
                                          std::string(str_at(&m, "provider").value_or("")), {}};
            const Json* reasoning = m.find("reasoning");
            if (const Json* thinking = m.find("thinking"); thinking && reasoning && reasoning->as_bool() && *reasoning->as_bool())
                if (const Json* levels = thinking->find("efforts"); levels && levels->as_array())
                    for (const auto& level : *levels->as_array())
                        if (level.as_string()) model.efforts.push_back(*level.as_string());
            out.push_back(std::move(model));
        }
    return out;
}

Result<contracts::SubagentTranscript> subagent(Engine& e, State& s, const std::string& id) {
    LOA_BIND(agents, command(e, "get_subagents"));
    bool addressable = false;
    if (const Json* list = agents->find("subagents"); list && list->as_array())
        for (const auto& a : *list->as_array()) {
            const auto status = str_at(&a, "status").value_or("");
            addressable |= str_at(&a, "id") == id && status != "completed" && status != "failed" && status != "aborted" && status != "cancelled";
        }
    auto& [next, records] = s.transcripts[id];
    LOA_BIND(page, command(e, "get_subagent_messages", {{"subagentId", id}, {"fromByte", next}}));
    const Json* entries = page->find("entries");
    const Json* next_byte = page->find("nextByte");
    if (!entries || !entries->as_array() || !next_byte || !next_byte->as_u64()) return kit::protocol("invalid subagent messages");
    if (const Json* reset = page->find("reset"); reset && reset->as_bool() && *reset->as_bool()) records.clear();
    for (const auto& entry : *entries->as_array()) records += json::dump(entry) + '\n';
    next = *next_byte->as_u64();
    core::MemorySink sink;
    if (!records.empty()) LOA_CHECK(native::import_str(records, sink, ""));
    return contracts::SubagentTranscript{sink.dom(), addressable};
}

void decode(Engine& e, State& s, Json frame) {
    const auto kind = str_at(&frame, "type").value_or("");
    if (kind == "host_tool_call") return host_tool(e, frame);
    if (kind == "host_uri_request")
        return (void)e.write(Object{{"type", "host_uri_result"}, {"id", frame.find("id") ? *frame.find("id") : Json()},
                                    {"isError", true}, {"error", "this host serves no URI schemes"}});
    if (kind == "host_tool_cancel" || kind == "host_uri_cancel" || !s.mapper) return;
    apply(e, s, InputFrame{std::move(frame)});
}

Dialect dialect() {
    auto s = std::make_shared<State>();
    Dialect d;
    d.launch = [](const contracts::SessionConfig& config, contracts::Mode mode, const core::Dom& dom) -> Result<contracts::Launch> {
        std::optional<std::string> resume;
        if (mode != contracts::Mode::start) {
            auto file = dom.root() ? dom.root()->str_attr(native::X_SESSION_FILE) : std::nullopt;
            if (!file) return kit::format("resuming omp needs the native session file in " + std::string(native::X_SESSION_FILE));
            resume = std::string(*file);
        }
        LOA_BIND(spec, spawn_spec(config, resume));
        return contracts::Launch{std::move(*spec), contracts::Wire::json_lines};
    };
    d.open = [s](Engine& e, contracts::Mode mode, const core::Dom& dom) { return open(e, *s, mode, dom); };
    d.send = [s](Engine& e, const contracts::Command& c) { return send(e, *s, c); };
    d.decode = [s](Engine& e, Json frame) { decode(e, *s, std::move(frame)); };
    d.closed = [s](Engine& e, const Error& why) {
        if (s->mapper) (void)s->mapper->ledger_mut().end_turn(e.writer(), core::TurnStatus::Error);
        runtime::log::debug("omp", why.msg);
    };
    d.state = [s] { return s->mapper ? s->mapper->state() : contracts::SessionState::Idle; };
    d.models = [](Engine& e) { return models(e); };
    d.subagent = [s](Engine& e, const std::string& id) { return subagent(e, *s, id); };
    d.framing = framing(s->wire);
    d.caps = {.set_model = true, .set_effort = true, .compact = true, .subagents = true, .list_models = true,
              .advisor_rules = true, .model_roles = true, .queue = true, .host_tools = true};
    return d;
}

// ---------------------------------------------------------------- account

// A short-lived `omp --mode rpc` for provider sign-in and model listing (no session DOM).
struct AccountRpc {
    std::shared_ptr<Wire> wire = std::make_shared<Wire>();
    std::mutex mutex;
    std::function<void(const Json&)> on_ui;
};

Result<std::unique_ptr<Engine>> account_rpc(const fs::path& program, const std::shared_ptr<AccountRpc>& a) {
    static core::MemorySink sink;
    Harness row;
    row.meta = {HARNESS, "omp", "", "", {}};
    row.dialect = [program, a] {
        Dialect d;
        d.launch = [program](const contracts::SessionConfig&, contracts::Mode, const core::Dom&) -> Result<contracts::Launch> {
            return contracts::Launch{{.program = program, .args = {"--mode", "rpc"}}, contracts::Wire::json_lines};
        };
        d.open = [a](Engine& e, contracts::Mode, const core::Dom&) { return handshake(e, *a->wire); };
        d.decode = [a](Engine&, Json frame) {
            std::scoped_lock lock(a->mutex);
            if (str_at(&frame, "type") == "extension_ui_request" && a->on_ui) a->on_ui(frame);
        };
        d.framing = framing(a->wire);
        return d;
    };
    return Engine::start(row, {}, contracts::Mode::start, sink);
}

Result<> provider_login(const fs::path& program, const std::string& provider, contracts::LoginChannel& channel) {
    namespace login = contracts::login;
    auto a = std::make_shared<AccountRpc>();
    std::mutex pending_mutex;
    std::optional<std::string> pending;
    {
        std::scoped_lock lock(a->mutex);
        a->on_ui = [&](const Json& ui) {
            const auto method = str_at(&ui, "method").value_or("");
            const auto text = [&](std::string_view key) { auto v = str_at(&ui, key); return v ? std::optional<std::string>(*v) : std::nullopt; };
            if (method == "open_url" && text("url")) {
                channel.update(login::Url{*text("url"), text("launchUrl"), text("instructions")});
                if (auto opened = account::open_url(*text("url")); !opened)
                    channel.update(login::Progress{"Could not open browser: " + opened.error().msg});
            } else if (method == "notify") {
                channel.update(login::Progress{text("message").value_or("")});
            } else if (method == "input" && text("id")) {
                std::scoped_lock p(pending_mutex);
                pending = text("id");
                channel.update(login::Prompt{text("title").value_or(""), text("placeholder")});
            } else if (method == "cancel") {
                std::scoped_lock p(pending_mutex);
                if (pending == text("targetId")) pending.reset();
            }
        };
    }
    auto e = account_rpc(program, a);
    if (!e) {
        channel.update(login::Failed{e.error().msg});
        return std::unexpected(e.error());
    }
    std::optional<Result<Json>> done;
    std::mutex done_mutex;
    std::jthread runner([&] {
        auto r = command(**e, "login", {{"providerId", provider}});
        std::scoped_lock lock(done_mutex);
        done = std::move(r);
    });
    for (;;) {
        {
            std::scoped_lock lock(done_mutex);
            if (done) break;
        }
        auto control = channel.next(std::chrono::milliseconds(100));
        if (!control) continue;
        std::scoped_lock p(pending_mutex);
        if (auto* input = std::get_if<contracts::SubmitInput>(&*control); input && pending) {
            (void)(*e)->write(Object{{"type", "extension_ui_response"}, {"id", *std::exchange(pending, std::nullopt)}, {"value", input->text}});
        } else if (!input) {
            if (pending) (void)(*e)->write(Object{{"type", "extension_ui_response"}, {"id", *pending}, {"cancelled", true}, {"timedOut", true}});
            (*e)->shutdown();
            channel.update(login::Cancelled{});
            return fail(Errc::cancelled, "login cancelled");
        }
    }
    runner = {};
    {
        std::scoped_lock lock(a->mutex);
        a->on_ui = nullptr;
    }
    if (!*done) {
        channel.update(login::Failed{done->error().msg});
        return std::unexpected(done->error());
    }
    channel.update(login::Succeeded{});
    return {};
}

Result<fs::path> config_path(const fs::path& program) {
    LOA_BIND(out, account::run_cli(program, {"config", "path"}));
    auto dir = kit::trim(out->out);
    if (!out->status.ok() || dir.empty()) return kit::protocol("omp config path failed");
    return fs::path(dir) / "config.yml";
}

Result<contracts::ModelSettings> read_model(const fs::path& program) {
    LOA_BIND(path, config_path(program));
    LOA_BIND(config, settings::omp::OmpConfig::load(*path));
    LOA_BIND(role, config->model_role("default"));
    if (!*role || (*role)->candidates.empty()) return contracts::ModelSettings{};
    const auto& selector = (*role)->candidates.front();
    return contracts::ModelSettings{selector.role ? "@" + selector.name : selector.name, selector.thinking};
}

Result<> write_model(const fs::path& program, const contracts::ModelSettings& settings) {
    namespace m = settings::omp;
    LOA_BIND(path, config_path(program));
    LOA_BIND(config, m::OmpConfig::load(*path));
    if (settings.model) {
        LOA_BIND(selector, m::Selector::parse(*settings.model));
        LOA_BIND(role, config->model_role("default"));
        auto candidates = *role ? std::move((*role)->candidates) : std::vector<m::Selector>{};
        m::Selector choice{selector->role, selector->name, settings.effort};
        if (candidates.empty()) candidates.push_back(std::move(choice));
        else candidates.front() = std::move(choice);
        LOA_CHECK(config->set_model_role("default", candidates));
    } else {
        LOA_CHECK(config->clear_model_role("default"));
    }
    return config->save();
}

contracts::AccountOps account_ops(std::optional<fs::path> exe) {
    const fs::path program = exe.value_or("omp");
    contracts::AccountOps ops;
    auto providers = [program]() -> Result<std::vector<contracts::Provider>> {
        auto a = std::make_shared<AccountRpc>();
        LOA_BIND(e, account_rpc(program, a));
        LOA_BIND(raw, command(**e, "get_login_providers"));
        std::vector<contracts::Provider> out;
        if (const Json* list = raw->find("providers"); list && list->as_array())
            for (const auto& p : *list->as_array()) {
                const Json* auth = p.find("authenticated");
                const Json* avail = p.find("available");
                out.push_back({std::string(str_at(&p, "id").value_or("")), std::string(str_at(&p, "name").value_or("")),
                               !avail || !avail->as_bool() || *avail->as_bool(), auth && auth->as_bool() && *auth->as_bool()});
            }
        return out;
    };
    ops.providers = providers;
    ops.status = [providers]() -> contracts::SignInState {
        auto list = providers();
        if (!list) return contracts::SignInUnknown{list.error().msg};
        if (std::ranges::any_of(*list, &contracts::Provider::authenticated))
            return contracts::SignedIn{{contracts::SignInMethod::Kind::OAuthToken, {}}};
        return contracts::SignedOut{};
    };
    ops.login = [](contracts::LoginKind, contracts::LoginChannel&) -> Result<> { return kit::unsupported(HARNESS, "login without a provider"); };
    ops.login_provider = [program](const std::string& provider, contracts::LoginChannel& c) { return provider_login(program, provider, c); };
    ops.credentials = [program](const std::string& provider) -> Result<std::vector<contracts::StoredCredential>> {
        auto a = std::make_shared<AccountRpc>();
        LOA_BIND(e, account_rpc(program, a));
        LOA_BIND(raw, command(**e, "get_logout_accounts", {{"providerId", provider}}));
        std::vector<contracts::StoredCredential> out;
        if (const Json* list = raw->find("accounts"); list && list->as_array())
            for (const auto& c : *list->as_array())
                if (const Json* id = c.find("credentialId"); id && id->as_i64()) {
                    const Json* active = c.find("active");
                    out.push_back({*id->as_i64(), std::string(str_at(&c, "label").value_or("")),
                                   std::string(str_at(&c, "detail").value_or("")), active && active->as_bool() && *active->as_bool()});
                }
        return out;
    };
    ops.logout_credential = [program](const std::string& provider, std::int64_t id) -> Result<std::optional<std::string>> {
        auto a = std::make_shared<AccountRpc>();
        LOA_BIND(e, account_rpc(program, a));
        LOA_BIND(raw, command(**e, "logout", {{"providerId", provider}, {"credentialId", id}}));
        if (auto source = str_at(&*raw, "remainingSource")) return std::string(*source);
        return std::nullopt;
    };
    ops.models = [program]() -> Result<std::vector<contracts::HarnessModel>> {
        auto a = std::make_shared<AccountRpc>();
        LOA_BIND(e, account_rpc(program, a));
        return omp::models(**e);
    };
    ops.efforts = settings::omp::THINKING_LEVELS;
    ops.config_path = [program] {
        auto p = config_path(program);
        return p ? std::optional(*p) : std::nullopt;
    };
    ops.read_model = [program] { return read_model(program); };
    ops.write_model = [program](const contracts::ModelSettings& m) { return omp::write_model(program, m); };
    ops.availability = [program] { return contracts::Availability::probe(program); };
    return ops;
}

// Runs `omp args` in a fresh agent dir holding `file` = `text`; omp's stdout, or `rejected`.
Result<std::string> validate(const fs::path& program, std::string_view file, std::string_view text, std::vector<std::string> args) {
    LOA_BIND(dir, runtime::TempDir::create());
    LOA_CHECK(runtime::fs::write_atomic(dir->path() / file, text));
    LOA_BIND(out, runtime::run({.program = program, .args = std::move(args),
                                .env = {{"PI_CODING_AGENT_DIR", dir->path().string()}, {"OMP_PROFILE", "default"}, {"PI_CONFIG_FILES", ""}},
                                .cwd = dir->path()},
                               {}, std::chrono::seconds(30)));
    if (!out->status.ok() || (file == "models.yml" && out->err.find("models.yml") != std::string::npos))
        return fail(Errc::rejected, std::string(file) + ": " + std::string(kit::trim(out->err)));
    return std::move(out->out);
}

} // namespace

} // namespace loa::harness::omp
namespace loa::harness {
namespace fs = std::filesystem;
namespace json = runtime::json;
using omp::validate;
Result<> validate_omp_config(const fs::path& program, std::string_view text, const std::vector<std::pair<std::string, Json>>& expected) {
    LOA_BIND(out, validate(program, "config.yml", text, {"config", "list", "--scope", "global", "--json"}));
    LOA_BIND(parsed, json::parse(*out));
    for (const auto& [key, value] : expected) {
        const Json* item = parsed->find(key);
        const Json* actual = item ? item->find("value") : nullptr;
        if ((actual ? *actual : Json()) != value) return fail(Errc::rejected, "config.yml: omp did not accept setting " + key);
    }
    return {};
}

Result<> validate_omp_models(const fs::path& program, std::string_view text) {
    return validate(program, "models.yml", text, {"models", "ls", "--json", "--no-extensions"}).transform([](auto&&) {});
}

} // namespace loa::harness
namespace loa::harness::omp {
Result<std::string> summarize(std::string_view instructions, std::string_view input, std::optional<std::string> model) {
    LOA_BIND(overlay, runtime::TempFile::create());
    LOA_CHECK(overlay->write_all(MEMORY_OFF));
    const std::string picked = model && !kit::trim(*model).empty() ? std::string(kit::trim(*model)) : "@smol";
    const auto cwd = fs::temp_directory_path();
    LOA_BIND(out, runtime::run({.program = "omp",
                                .args = {"-p", "--mode", "text", "--no-session", "--no-tools", "--no-title", "--no-context-files",
                                         "--no-rules", "--no-skills", "--no-extensions", "--no-lsp", "--model", picked,
                                         "--config", overlay->path().string(), "--cwd", cwd.string()},
                                .cwd = cwd},
                               std::string(instructions) + std::string(input), std::chrono::seconds(180)));
    if (!out->status.ok())
        return fail(Errc::io, "omp exited with " + out->status.to_string() + ": " + std::string(runtime::text::clip(kit::trim(out->err), 2000)));
    if (!runtime::text::valid_utf8(out->out)) return kit::protocol("omp printed invalid UTF-8");
    return std::move(out->out);
}

Harness omp_row() {
    static constexpr contracts::HarnessMeta meta{HARNESS, "omp", "harness.omp", "omp (from PATH)", {APPROVAL_MODES, true, false}};
    contracts::NativeOps native{native::discover,
                                [](const fs::path& file, core::PatchSink& sink) { return native::import(file, sink, ""); },
                                native::export_file};
    return {meta, dialect, account_ops, native};
}

} // namespace loa::harness::omp

namespace loa::harness {
Result<std::string> summarize(std::string_view instructions, std::string_view input, std::optional<std::string> model) {
    return omp::summarize(instructions, input, std::move(model));
}
} // namespace loa::harness
