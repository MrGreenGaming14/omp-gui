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
#include "loa/settings/models/config.hpp"
#include "loa/settings/models/selector.hpp"
#include "mapper.hpp"
#include "native.hpp"
#include "rpc/frames.hpp"

namespace loa::harness::omp {

namespace fs = std::filesystem;
namespace json = runtime::json;
using json::Object;
using kit::jx::str_at;

namespace {

constexpr std::string_view HARNESS = "omp";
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

// What the reader thread learns before `open` may look: the `ready` frame and chunk state.
struct Wire {
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<rpc::Ready> ready;
    rpc::Reassembler reassembler{rpc::DEFAULT_REASSEMBLY_LIMIT};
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
            auto chunk = rpc::decode_as<rpc::Chunk>(msg);
            auto bytes = chunk ? wire->reassembler.push(*chunk) : std::unexpected(rpc::ChunkError{rpc::ChunkError::Length, "bad chunk"});
            if (!bytes || !*bytes) {
                if (!bytes) runtime::log::warn("loa::harness", "dropped a chunk sequence: " + bytes.error().message);
                return std::nullopt;
            }
            auto frame = json::parse(**bytes);
            if (!frame || str_at(&*frame, "type") == "rpc_chunk") return std::nullopt;
            msg = std::move(*frame);
        } else if (auto err = wire->reassembler.interrupt()) {
            runtime::log::warn("loa::harness", "dropped an interrupted chunk sequence: " + err->message);
        }
        if (str_at(&msg, "type") == "ready") {
            if (const Json* bytes = msg.find("maxReassembledFrameBytes"); bytes && bytes->as_u64())
                wire->reassembler = rpc::Reassembler(*bytes->as_u64());
            auto ready = rpc::decode_as<rpc::Ready>(msg);
            wire->ready = ready ? *ready : rpc::Ready{};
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
    std::uint32_t chosen = 0;
    const auto offered = wire.ready->offered_versions();
    for (auto v : offered)
        if (v >= MIN_PROTOCOL && v <= MAX_PROTOCOL) chosen = std::max(chosen, v);
    lock.unlock();
    if (!chosen) return fail(Errc::unsupported, "omp offers no RPC protocol in 1..=2");
    if (chosen >= 2) LOA_CHECK(e.request("negotiate_protocol", rpc::to_json(rpc::command::NegotiateProtocol{chosen})));
    return {};
}

Result<Json> command(Engine& e, const rpc::Command& c) {
    Json frame = rpc::to_json(c);
    const auto type = std::string(str_at(&frame, "type").value_or(""));
    return e.request(type, std::move(frame));
}

struct State {
    std::shared_ptr<Wire> wire = std::make_shared<Wire>();
    std::optional<Mapper> mapper;
    std::uint64_t next = 1;
    std::map<std::string, std::pair<std::uint64_t, std::string>> transcripts; // subagent id -> next byte, records
};

void apply(Engine& e, State& s, Input input) {
    auto replies = s.mapper->apply(std::move(input), e.writer());
    if (!replies) return runtime::log::warn("omp", "couldn't record omp's activity: " + replies.error().msg);
    for (const auto& reply : *replies) (void)e.write(rpc::to_json(reply.response));
    if (s.mapper->take_rename()) {
        // omp titles the session once a turn completed; the mapper hides the command's output.
        e.spawn([&e, &s] {
            auto ack = e.request("prompt", rpc::to_json(rpc::command::Prompt{std::string(RENAME), {}, std::nullopt}), RENAME_ACK);
            if (!ack) e.locked([&] { s.mapper->rename_failed(); });
        });
    }
}

void host_tool(Engine& e, const Json& frame) {
    auto call = rpc::decode_as<rpc::HostToolCall>(frame);
    const auto id = std::string(str_at(&frame, "id").value_or(""));
    e.spawn([&e, call = std::move(call), id] {
        rpc::HostToolOutput out = rpc::HostToolOutput::error("invalid host tool call");
        if (call) {
            auto r = kit::host_tool(e, call->tool_name, json::dump(call->arguments));
            if (!r) out = rpc::HostToolOutput::error(r.error().msg);
            else {
                std::vector<rpc::ToolContent> blocks;
                for (auto& block : r->blocks) {
                    if (auto* text = std::get_if<contracts::TextBlock>(&block)) blocks.emplace_back(rpc::TextContent{text->text});
                    else if (auto* img = std::get_if<contracts::ImageBlock>(&block))
                        blocks.emplace_back(rpc::ImageContent{
                            core::base64::encode({reinterpret_cast<const std::uint8_t*>(img->data.data()), img->data.size()}), img->mime});
                }
                out = rpc::HostToolOutput::blocks(std::move(blocks));
            }
        }
        (void)e.write(out.result_json(id));
    });
}

Result<> open(Engine& e, State& s, contracts::Mode mode, const core::Dom& dom) {
    const auto& config = e.config();
    LOA_CHECK(handshake(e, *s.wire));
    for (const rpc::Command& c : {rpc::Command(rpc::command::SetEventFilter{std::nullopt, rpc::MessageUpdates::Delta}),
                                  rpc::Command(rpc::command::SetSubagentSubscription{rpc::SubagentLevel::Events}),
                                  rpc::Command(rpc::command::SetAskDialog{true})})
        LOA_CHECK(command(e, c));
    if (!config.host_tools.empty()) {
        std::vector<rpc::HostToolDefinition> tools;
        for (const auto& tool : config.host_tools) {
            LOA_BIND(schema, json::parse(tool.input_schema));
            tools.push_back({tool.name, std::nullopt, tool.description, std::move(*schema), std::nullopt, "essential"});
        }
        LOA_CHECK(command(e, rpc::command::SetHostTools{std::move(tools)}));
    }
    if (mode == contracts::Mode::fork) {
        LOA_BIND(forked, command(e, rpc::command::Fork{}));
        if (auto r = rpc::decode_as<rpc::CancellationResult>(*forked); r && r->cancelled) return kit::protocol("omp cancelled the fork");
    }
    LOA_BIND(raw, command(e, rpc::command::GetState{}));
    LOA_BIND(state, rpc::decode_as<rpc::SessionState>(*raw));
    const auto w = e.writer();
    core::NodeId root;
    if (mode == contracts::Mode::start) {
        LOA_BIND(r, kit::insert_root(w, HARNESS, config));
        root = *r;
    } else {
        root = dom.root()->id;
    }
    if (!state->session_id.empty()) LOA_CHECK(w.set(root, core::attr::NATIVE_ID, state->session_id));
    if (state->session_file) LOA_CHECK(w.set(root, native::X_SESSION_FILE, *state->session_file));
    if (state->model) LOA_CHECK(w.set(root, core::attr::MODEL, state->model->selector()));
    const auto title = mode == contracts::Mode::start ? std::nullopt : dom.root()->str_attr(core::attr::TITLE);
    s.mapper.emplace(root);
    s.mapper->titled((title && !title->empty()) || config.named);
    return {};
}

Result<> prompt(Engine& e, State& s, const contracts::Prompt& p) {
    std::vector<rpc::ImageContent> images;
    for (const auto& a : p.attachments) {
        if (!a.mime || !a.mime->starts_with("image/")) continue;
        auto encoded = kit::read_base64(a.path);
        if (!encoded) return fail(Errc::io, "reading " + a.path.string());
        images.push_back({std::move(*encoded), *a.mime});
    }
    const std::string id = "p" + std::to_string(s.next++);
    apply(e, s, Sent{id, p});
    Json frame = rpc::to_json(rpc::command::Prompt{p.text, std::move(images), rpc::StreamingBehavior::FollowUp});
    frame.set("id", id);
    auto ack = e.request("prompt", std::move(frame));
    if (!ack) {
        s.mapper->withdraw(id);
        return std::unexpected(ack.error());
    }
    if (auto parsed = rpc::decode_as<rpc::PromptAck>(*ack); parsed && parsed->agent_invoked == false)
        apply(e, s, InputFrame{rpc::Frame{rpc::Event{rpc::event::PromptResult{id, false, rpc::PromptStatus::Completed, std::nullopt, true}}}});
    return {};
}

Result<> message_subagent(Engine& e, const contracts::SubagentSend& c) {
    if (kit::trim(c.text).empty()) return kit::protocol("empty message");
    auto result = command(e, rpc::command::SteerSubagent{c.id, c.text});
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
                return command(e, rpc::command::AbortAndRestoreQueue{}).transform([](auto&&) {});
            } else if constexpr (std::is_same_v<T, contracts::Answer>) {
                LOA_BIND(reply, s.mapper->answer(c.decision, c, w));
                if (!*reply) return {};
                LOA_CHECK(e.write(rpc::to_json((*reply)->response)));
                if ((*reply)->steer) LOA_CHECK(command(e, rpc::command::Steer{*(*reply)->steer}));
                return {};
            } else if constexpr (std::is_same_v<T, contracts::SetModel>) {
                if (c.role) return kit::unsupported(HARNESS, "model role updates over RPC");
                auto parts = kit::split_model(c.model);
                if (!parts || parts->first.empty() || parts->second.empty())
                    return kit::protocol("model `" + c.model + "` isn't a provider/model selector");
                LOA_BIND(raw, command(e, rpc::command::SetModel{parts->first, parts->second}));
                LOA_BIND(info, rpc::decode_as<rpc::ModelInfo>(*raw));
                return w.set(s.mapper->session(), core::attr::MODEL, info->selector());
            } else if constexpr (std::is_same_v<T, contracts::SetEffort>) {
                LOA_CHECK(command(e, rpc::command::SetThinkingLevel{c.effort}));
                return w.set(s.mapper->session(), core::attr::EFFORT, c.effort);
            } else if constexpr (std::is_same_v<T, contracts::Compact>) {
                return command(e, rpc::command::Compact{c.instructions}).transform([](auto&&) {});
            } else if constexpr (std::is_same_v<T, contracts::SubagentSend>) {
                return message_subagent(e, c);
            } else {
                return kit::unsupported(HARNESS, "set_mode");
            }
        },
        cmd);
}

Result<std::vector<contracts::HarnessModel>> models(Engine& e) {
    LOA_BIND(raw, command(e, rpc::command::GetAvailableModels{}));
    LOA_BIND(list, rpc::decode_as<rpc::ModelList>(*raw));
    std::vector<contracts::HarnessModel> out;
    for (const auto& m : list->models) {
        contracts::HarnessModel model{m.selector(), m.name.empty() ? m.id : m.name, m.provider, {}};
        if (const Json* efforts = Json(m.extra).find("thinking"); m.reasoning && efforts)
            if (const Json* levels = efforts->find("efforts"); levels && levels->as_array())
                for (const auto& level : *levels->as_array())
                    if (level.as_string()) model.efforts.push_back(*level.as_string());
        out.push_back(std::move(model));
    }
    return out;
}

Result<contracts::SubagentTranscript> subagent(Engine& e, State& s, const std::string& id) {
    LOA_BIND(raw_agents, command(e, rpc::command::GetSubagents{}));
    LOA_BIND(agents, rpc::decode_as<rpc::SubagentList>(*raw_agents));
    const bool addressable = std::ranges::any_of(agents->subagents, [&](const auto& a) {
        return a.id == id && a.status != "completed" && a.status != "failed" && a.status != "aborted" && a.status != "cancelled";
    });
    auto& [next, records] = s.transcripts[id];
    LOA_BIND(raw, command(e, rpc::command::GetSubagentMessages{id, next}));
    LOA_BIND(page, rpc::decode_as<rpc::SubagentMessages>(*raw));
    if (page->reset) records.clear();
    for (const auto& entry : page->entries) records += json::dump(entry) + '\n';
    next = page->next_byte;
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
    apply(e, s, InputFrame{rpc::frame_from_json(std::move(frame))});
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
    std::function<void(rpc::UiRequest)> on_ui;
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
            auto f = rpc::frame_from_json(std::move(frame));
            std::scoped_lock lock(a->mutex);
            if (auto* ui = std::get_if<rpc::UiRequest>(&f); ui && a->on_ui) a->on_ui(std::move(*ui));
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
        a->on_ui = [&](rpc::UiRequest ui) {
            if (auto* url = std::get_if<rpc::ui::OpenUrl>(&ui)) {
                channel.update(login::Url{url->url, url->launch_url, url->instructions});
                if (auto opened = account::open_url(url->url); !opened)
                    channel.update(login::Progress{"Could not open browser: " + opened.error().msg});
            } else if (auto* note = std::get_if<rpc::ui::Notify>(&ui)) {
                channel.update(login::Progress{note->message});
            } else if (auto* input = std::get_if<rpc::ui::Input>(&ui)) {
                std::scoped_lock p(pending_mutex);
                pending = input->id;
                channel.update(login::Prompt{input->title, input->placeholder});
            } else if (auto* cancel = std::get_if<rpc::ui::Cancel>(&ui)) {
                std::scoped_lock p(pending_mutex);
                if (pending == cancel->target_id) pending.reset();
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
        auto r = command(**e, rpc::command::Login{provider});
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
            (void)(*e)->write(rpc::to_json(rpc::UiResponse(rpc::ui_response::Value{*std::exchange(pending, std::nullopt), input->text})));
        } else if (!input) {
            if (pending) (void)(*e)->write(rpc::to_json(rpc::UiResponse(rpc::ui_response::Cancelled{*pending, true})));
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

Error config_error(const settings::models::Error& e) { return Error(Errc::invalid_argument, e.to_string()); }

Result<contracts::ModelSettings> read_model(const fs::path& program) {
    namespace m = settings::models;
    LOA_BIND(path, config_path(program));
    auto config = m::config::OmpConfig::load(*path);
    if (!config) return std::unexpected(config_error(config.error()));
    auto role = config->model_role("default");
    if (!role) return std::unexpected(config_error(role.error()));
    if (!*role || (*role)->candidates.empty()) return contracts::ModelSettings{};
    const auto& selector = (*role)->candidates.front();
    return contracts::ModelSettings{selector.is_role() ? "@" + selector.name() : selector.name(), selector.thinking()};
}

Result<> write_model(const fs::path& program, const contracts::ModelSettings& settings) {
    namespace m = settings::models;
    LOA_BIND(path, config_path(program));
    auto config = m::config::OmpConfig::load(*path);
    if (!config) return std::unexpected(config_error(config.error()));
    auto check = [](auto r) -> Result<> { return r ? Result<>{} : std::unexpected(config_error(r.error())); };
    if (settings.model) {
        auto selector = m::selector::Selector::parse(*settings.model);
        auto role = config->model_role("default");
        if (!selector || !role) return std::unexpected(config_error(selector ? role.error() : selector.error()));
        auto candidates = *role ? std::move((*role)->candidates) : std::vector<m::selector::Selector>{};
        auto choice = selector->is_role() ? m::selector::Selector::role(selector->name(), settings.effort)
                                          : m::selector::Selector::model(selector->name(), settings.effort);
        if (candidates.empty()) candidates.push_back(std::move(choice));
        else candidates.front() = std::move(choice);
        LOA_CHECK(check(config->set_model_role("default", candidates)));
    } else {
        LOA_CHECK(check(config->clear_model_role("default")));
    }
    return check(config->save());
}

contracts::AccountOps account_ops(std::optional<fs::path> exe) {
    const fs::path program = exe.value_or("omp");
    contracts::AccountOps ops;
    auto providers = [program]() -> Result<std::vector<contracts::Provider>> {
        auto a = std::make_shared<AccountRpc>();
        LOA_BIND(e, account_rpc(program, a));
        LOA_BIND(raw, command(**e, rpc::command::GetLoginProviders{}));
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
    ops.logout_provider = [program](const std::string& provider) -> Result<> {
        auto a = std::make_shared<AccountRpc>();
        LOA_BIND(e, account_rpc(program, a));
        LOA_BIND(raw, command(**e, rpc::command::GetLogoutAccounts{provider}));
        if (const Json* list = raw->find("accounts"); list && list->as_array())
            for (const auto& account : *list->as_array())
                if (const Json* id = account.find("credentialId"); id && id->as_i64())
                    LOA_CHECK(command(**e, rpc::command::Logout{provider, *id->as_i64()}));
        return {};
    };
    ops.models = [program]() -> Result<std::vector<contracts::HarnessModel>> {
        auto a = std::make_shared<AccountRpc>();
        LOA_BIND(e, account_rpc(program, a));
        return omp::models(**e);
    };
    ops.efforts = settings::models::selector::THINKING_LEVELS;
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
