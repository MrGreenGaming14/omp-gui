// JSON-RPC helpers, the MCP model types, and the client connection.

#include "rpc.hpp"

#include <algorithm>
#include <format>
#include <iterator>

namespace loa::mcp {

namespace model {

namespace {

std::optional<std::string> opt(const Json& object, std::string_view key) {
    const auto* text = rpc::str(&object, key);
    return text ? std::optional(*text) : std::nullopt;
}

std::expected<std::string, std::string> req(const Json& object, std::string_view key) {
    const auto* text = rpc::str(&object, key);
    if (!text) return std::unexpected("missing or invalid `" + std::string(key) + "`");
    return *text;
}

} // namespace

std::expected<Tool, std::string> Tool::from_json(const Json& value) {
    if (!value.is_object()) return std::unexpected(std::string("a tool isn't an object"));
    auto name = req(value, "name");
    if (!name) return std::unexpected(name.error());
    Tool tool{std::move(*name), opt(value, "title"), opt(value, "description"), {}, value};
    if (const auto* schema = value.find("inputSchema"); schema && schema->as_object()) tool.input_schema = *schema->as_object();
    return tool;
}

std::expected<Resource, std::string> Resource::from_json(const Json& value) {
    if (!value.is_object()) return std::unexpected(std::string("a resource isn't an object"));
    auto uri = req(value, "uri");
    if (!uri) return std::unexpected(uri.error());
    auto name = req(value, "name");
    if (!name) return std::unexpected(name.error());
    return Resource{std::move(*uri), std::move(*name), opt(value, "description"), opt(value, "mimeType"), value};
}

std::expected<ResourceContents, std::string> resource_contents_from_json(const Json& value) {
    if (!value.is_object()) return std::unexpected(std::string("resource contents aren't an object"));
    auto uri = req(value, "uri");
    if (!uri) return std::unexpected(uri.error());
    auto mime = opt(value, "mimeType");
    if (auto text = opt(value, "text")) return TextResourceContents{std::move(*uri), std::move(mime), std::move(*text)};
    if (auto blob = opt(value, "blob")) return BlobResourceContents{std::move(*uri), std::move(mime), std::move(*blob)};
    return std::unexpected(std::string("resource contents have neither `text` nor `blob`"));
}

const std::string* CallToolResult::text(std::size_t index) const {
    if (index >= content.size()) return nullptr;
    const auto* kind = rpc::str(&content[index], "type");
    return kind && *kind == "text" ? rpc::str(&content[index], "text") : nullptr;
}

std::expected<CallToolResult, std::string> CallToolResult::from_json(const Json& value) {
    if (!value.is_object()) return std::unexpected(std::string("a tool result isn't an object"));
    CallToolResult result;
    if (const auto* content = value.find("content"); content && content->as_array()) result.content = *content->as_array();
    if (const auto* structured = value.find("structuredContent"); structured && !structured->is_null()) result.structured_content = *structured;
    if (const auto* error = value.find("isError"); error && error->as_bool()) result.is_error = *error->as_bool();
    return result;
}

} // namespace model

namespace rpc {

bool known(std::string_view v) noexcept { return std::ranges::find(KNOWN, v) != KNOWN.end(); }

std::string negotiate(std::string_view requested) {
    return std::string(has_initialize(requested) && known(requested) ? requested : V_2025_11_25);
}

const std::string* str(const Json* object, std::string_view key) noexcept {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

bool is_request(const Json& message) noexcept { return str(&message, "method") && message.find("id"); }

Json reply(const Json& id, Json result) { return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}; }

Json error_reply(const Json& id, Json error) { return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(error)}}; }

Json failure(const Json& id, std::int64_t code, std::string message) {
    return error_reply(id, json::Object{{"code", code}, {"message", std::move(message)}});
}

Json unsupported(const Json& id, std::string_view requested) {
    json::Array list(KNOWN.begin(), KNOWN.end());
    return error_reply(id, json::Object{{"code", -32022},
                                        {"message", "Unsupported protocol version"},
                                        {"data", json::Object{{"requested", requested}, {"supported", std::move(list)}}}});
}

const Json* request_meta(const Json& message) noexcept {
    const auto* params = message.find("params");
    return params ? params->find("_meta") : nullptr;
}

const std::string* meta_version(const Json* meta) noexcept { return str(meta, META_VERSION); }

std::optional<std::string> missing_meta(const Json* meta) {
    std::string keys;
    if (!meta_version(meta)) keys = META_VERSION;
    const auto* caps = meta ? meta->find(META_CLIENT_CAPS) : nullptr;
    if (!caps || !caps->is_object()) keys += (keys.empty() ? "" : ", ") + std::string(META_CLIENT_CAPS);
    if (keys.empty()) return std::nullopt;
    return "request _meta is missing or has malformed required fields: " + keys;
}

std::optional<std::string> last_nonempty_line(std::string_view text) {
    while (!text.empty()) {
        const auto start = text.rfind('\n', text.size() - 1);
        auto line = start == std::string_view::npos ? text : text.substr(start + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.find_first_not_of(" \t\r\f\v") != std::string_view::npos) return std::string(line);
        if (start == std::string_view::npos) break;
        text = text.substr(0, start);
    }
    return std::nullopt;
}

namespace {

constexpr std::string_view CLOSED = "Transport closed";

// `Duration`'s `Debug` form: `30s`, `10ms`, `1.5s`.
std::string duration_text(std::chrono::milliseconds d) {
    const auto ms = d.count();
    if (ms % 1000 == 0) return std::format("{}s", ms / 1000);
    if (ms < 1000) return std::format("{}ms", ms);
    std::string frac = std::format("{:03}", ms % 1000);
    while (frac.ends_with('0')) frac.pop_back();
    return std::format("{}.{}s", ms / 1000, frac);
}

} // namespace

Result<std::shared_ptr<Connection>> Connection::open(const ServerSpec& spec, std::chrono::milliseconds timeout, std::stop_token stop) {
    auto failed = [&](const std::string& message) { return std::unexpected(Error::connect(spec.name, message)); };
    std::shared_ptr<Connection> c(new Connection());
    Sink sink{[raw = c.get()](std::string_view text) {
                  auto parsed = json::parse(text);
                  if (!parsed) return;
                  if (const auto* batch = parsed->as_array())
                      for (const auto& item : *batch) raw->dispatch(item);
                  else raw->dispatch(*parsed);
              },
              [raw = c.get()] { raw->on_closed(); }};
    if (const auto* stdio = std::get_if<StdioSpec>(&spec.transport)) {
        auto transport = spawn_stdio(*stdio, std::move(sink));
        if (!transport) return failed("can't run `" + stdio->command + "`: " + transport.error());
        c->transport_ = std::move(*transport);
    } else {
        c->transport_ = open_http(std::get<HttpSpec>(spec.transport), std::move(sink));
    }

    const Cancel cancel{stop, Clock::now() + timeout};
    // rmcp's legacy startup: `initialize` naming the newest version, without `_meta`.
    json::Object client_info{{"name", "loa"}, {"version", "0.1.0"}};
    auto result = c->exchange("initialize",
                              json::Object{{"protocolVersion", MODERN}, {"capabilities", json::Object{}}, {"clientInfo", client_info}},
                              cancel);
    if (!result) {
        const bool timed_out = !stop.stop_requested() && cancel.expired();
        std::string message = timed_out ? "no handshake within " + duration_text(timeout) : result.error();
        if (auto last = timed_out ? std::nullopt : c->last_line()) message += ": " + *last;
        c->close();
        return failed(message);
    }
    if (const auto* caps = result->find("capabilities")) c->capabilities_ = *caps;
    const auto* v = str(&*result, "protocolVersion");
    std::string version(v ? *v : std::string(V_2025_11_25));
    // Past the handshake every request names the version and the client in `_meta`.
    if (!has_initialize(version))
        c->client_meta_ = json::Object{
            {std::string(META_VERSION), version}, {std::string(META_CLIENT_INFO), std::move(client_info)}, {std::string(META_CLIENT_CAPS), json::Object{}}};
    c->transport_->initialized(version);
    c->send(json::Object{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    return c;
}

void Connection::close() {
    if (transport_) transport_->close();
    on_closed();
}

void Connection::on_closed() {
    std::lock_guard lock(mutex_);
    closed_ = true;
    for (auto& [id, slot] : pending_)
        if (!slot->done) {
            slot->result = std::unexpected(std::string(CLOSED));
            slot->done = true;
        }
    changed_.notify_all();
}

void Connection::send(Json message) { (void)transport_->send(json::dump(message), {}); }

std::expected<Json, std::string> Connection::request(std::string_view method, Json params, const Cancel& cancel) {
    // `_meta` leads: the client context once the version has no handshake, then a fresh progress token.
    json::Object meta;
    {
        std::lock_guard lock(mutex_);
        if (client_meta_) meta = *client_meta_;
        meta.emplace_back("progressToken", next_progress_++);
    }
    json::Object out{{"_meta", std::move(meta)}};
    if (auto* fields = params.as_object()) std::ranges::move(*fields, std::back_inserter(out));
    return exchange(method, std::move(out), cancel);
}

std::expected<Json, std::string> Connection::exchange(std::string_view method, Json params, const Cancel& cancel) {
    auto slot = std::make_shared<Pending>();
    std::int64_t id = 0;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return std::unexpected(std::string(CLOSED));
        id = next_id_++;
        pending_.emplace(id, slot);
    }
    json::Object message{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}};
    auto sent = transport_->send(json::dump(Json(std::move(message))), cancel);
    std::unique_lock lock(mutex_);
    auto ready = [&] { return slot->done; };
    if (!slot->done && sent && !transport_->synchronous()) {
        if (cancel.deadline) changed_.wait_until(lock, cancel.stop, *cancel.deadline, ready);
        else changed_.wait(lock, cancel.stop, ready);
    }
    pending_.erase(id);
    if (slot->done) return std::move(slot->result);
    if (!sent) return std::unexpected(sent.error());
    if (transport_->synchronous()) return std::unexpected(std::string("the server sent no response"));
    return std::unexpected(std::string(cancel.stop.stop_requested() ? "cancelled" : "timed out"));
}

void Connection::dispatch(const Json& message) {
    if (!message.is_object()) return;
    const auto* method = message.find("method");
    const auto* id = message.find("id");
    if (!method) {
        auto key = id ? id->as_i64() : std::nullopt;
        if (!key) return;
        std::lock_guard lock(mutex_);
        auto it = pending_.find(*key);
        if (it == pending_.end() || it->second->done) return;
        auto& slot = *it->second;
        if (const auto* error = message.find("error")) {
            const auto code = error->find("code") ? error->find("code")->as_i64() : std::nullopt;
            const auto* text = str(error, "message");
            slot.result = std::unexpected("Mcp error: " + (code ? std::to_string(*code) : "?") + ": " + (text ? *text : ""));
        } else {
            const auto* result = message.find("result");
            slot.result = result ? *result : Json();
        }
        slot.done = true;
        changed_.notify_all();
        return;
    }
    const auto* name = method->as_string();
    if (!name) return;
    if (id) {
        // A request from the server: answer pings, refuse the rest.
        send(*name == "ping" ? reply(*id, json::Object{}) : failure(*id, -32601, "Method not found"));
        return;
    }
    std::lock_guard lock(mutex_);
    notifications_.push_back(*name);
    changed_.notify_all();
}

Connection::Wake Connection::wait(std::stop_token stop, std::string& method) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, stop, [&] { return closed_ || !notifications_.empty(); });
    if (closed_) return Wake::Closed;
    if (notifications_.empty()) return Wake::Stopped;
    method = std::move(notifications_.front());
    notifications_.pop_front();
    return Wake::Notification;
}

std::expected<model::CallToolResult, std::string> Connection::call_tool(std::string_view name, std::optional<model::JsonObject> args) {
    json::Object params{{"name", name}};
    if (args) params.emplace_back("arguments", std::move(*args));
    auto result = request("tools/call", std::move(params));
    if (!result) return std::unexpected(result.error());
    return model::CallToolResult::from_json(*result);
}

std::expected<std::vector<model::ResourceContents>, std::string> Connection::read_resource(std::string_view uri) {
    auto result = request("resources/read", json::Object{{"uri", uri}});
    if (!result) return std::unexpected(result.error());
    std::vector<model::ResourceContents> out;
    if (const auto* contents = result->find("contents"); contents && contents->as_array())
        for (const auto& item : *contents->as_array()) {
            auto parsed = model::resource_contents_from_json(item);
            if (!parsed) return std::unexpected(parsed.error());
            out.push_back(std::move(*parsed));
        }
    return out;
}

} // namespace rpc

} // namespace loa::mcp
