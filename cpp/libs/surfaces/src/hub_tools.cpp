// The agent's surface tools, their host-tool form and the loopback MCP endpoint.

#include <asio.hpp>
#include <asio/use_future.hpp>

#include <unistd.h>

#include <charconv>
#include <cstring>
#include <fstream>

#include "loa/core/base64.hpp"
#include "loa/core/schema.hpp"
#include "loa/mcp/httpd.hpp"
#include "loa/mcp/toolkit.hpp"
#include "loa/runtime/text.hpp"
#include "loa/runtime/time.hpp"
#include "loa/surfaces/hub.hpp"

namespace loa::surfaces {

namespace json = runtime::json;
using contracts::CallCtx;
using contracts::Json;
using contracts::ToolOutput;
using contracts::ToolResult;

namespace {

// ---- arguments ----------------------------------------------------------------------------

using Parsed = std::expected<void, std::string>;

std::expected<std::string, std::string> str(const Json& a, std::string_view key) {
    const auto* v = a.find(key);
    if (!v || !v->as_string()) return std::unexpected("missing string field `" + std::string(key) + "`");
    return *v->as_string();
}

std::expected<float, std::string> num(const Json& a, std::string_view key, std::optional<float> fallback = std::nullopt) {
    const auto* v = a.find(key);
    if ((!v || v->is_null()) && fallback) return *fallback;
    if (!v || !v->as_f64()) return std::unexpected("missing number field `" + std::string(key) + "`");
    return float(*v->as_f64());
}

std::string fmt(float v) {
    char buf[64];
    return std::string(buf, std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed).ptr);
}

ToolResult pretty(const json::Value& value) { return ToolOutput::text(json::dump_pretty(value)); }

// Schemas, as JSON Schema text.
#define LOA_URI R"("uri":{"type":"string","description":"The surface, e.g. surface://browser/tab1"})"
constexpr std::string_view NO_ARGS = R"({"type":"object","properties":{},"additionalProperties":false})";
constexpr std::string_view URI_ARGS = R"({"type":"object","properties":{)" LOA_URI R"(},"required":["uri"],"additionalProperties":false})";
constexpr std::string_view CLICK_ARGS = R"({"type":"object","properties":{)" LOA_URI R"(,
"x":{"type":"number","description":"Pixels from the left edge of the surface"},
"y":{"type":"number","description":"Pixels from the top edge of the surface"},
"button":{"enum":["left","middle","right"],"default":"left"},
"count":{"type":"integer","minimum":1,"maximum":3,"default":1,"description":"2 for a double click, 3 for a triple click"},
"modifiers":{"type":"array","items":{"enum":["shift","ctrl","alt","meta"]},"description":"Keys held during the click"}},
"required":["uri","x","y"],"additionalProperties":false})";
constexpr std::string_view TYPE_ARGS = R"({"type":"object","properties":{)" LOA_URI R"(,"text":{"type":"string"},
"submit":{"type":"boolean","default":false,"description":"Press Enter after the text"}},"required":["uri","text"],"additionalProperties":false})";
constexpr std::string_view SCROLL_ARGS = R"({"type":"object","properties":{)" LOA_URI R"(,"x":{"type":"number"},"y":{"type":"number"},
"dx":{"type":"number","default":0,"description":"Pixels to scroll right"},"dy":{"type":"number","default":0,"description":"Pixels to scroll down"}},
"required":["uri","x","y"],"additionalProperties":false})";
constexpr std::string_view URL_ARGS = R"({"type":"object","properties":{"url":{"type":"string"}},"required":["url"],"additionalProperties":false})";
constexpr std::string_view NAVIGATE_ARGS = R"({"type":"object","properties":{)" LOA_URI R"(,"url":{"type":"string"}},"required":["uri","url"],"additionalProperties":false})";
constexpr std::string_view DATA_ARGS = R"({"type":"object","properties":{"uri":{"type":"string","description":"The surface, e.g. surface://docs/1"},
"query":{"type":"object","description":"Structured data of a document surface","properties":{
"kind":{"enum":["info","text","sheets","cells","outline","slides"]},
"page":{"type":["integer","null"],"minimum":0},"sheet":{"type":["string","null"]},"range":{"type":"string","description":"A1 notation, e.g. A1:C10"}},
"required":["kind"]}},"required":["uri","query"],"additionalProperties":false})";
#undef LOA_URI

struct Ctx {
    std::shared_ptr<SurfaceHub> hub;
    std::optional<std::string> scope;

    std::expected<cs::SurfaceUri, std::string> uri(const Json& a) const {
        auto text = str(a, "uri");
        if (!text) return std::unexpected(text.error());
        auto uri = cs::SurfaceUri::parse(*text);
        if (!uri) return std::unexpected(uri.error().message());
        if (scope && uri->server() != *scope) return std::unexpected(uri->as_str() + " isn't a " + *scope + " surface");
        return std::move(*uri);
    }
    Awaitable<std::expected<Opened, std::string>> opened(const Json& a, bool pixel) const {
        auto u = uri(a);
        if (!u) co_return std::unexpected(u.error());
        OpenRequest req = open_request::Uri{std::move(*u)};
        auto o = co_await hub->open(std::move(req));
        if (!o) co_return std::unexpected(o.error().msg);
        if (pixel && o->info.mode == cs::SurfaceMode::Document)
            co_return std::unexpected(o->info.uri.as_str() + " is a document; read it with " + std::string(DOCUMENT_DATA) + " or " + std::string(SCREENSHOT));
        co_return std::move(*o);
    }
    std::expected<std::shared_ptr<browser::Tab>, std::string> tab(const Json& a) const {
        auto u = uri(a);
        if (!u) return std::unexpected(u.error());
        auto t = hub->tab(*u);
        if (!t) return std::unexpected(t.error().msg);
        return *t;
    }
    Awaitable<Parsed> input(const Opened& o, std::vector<cs::Input> inputs) const {
        for (auto& in : inputs) {
            cs::InputEvent event{hub->next_tool_input_seq(), runtime::time::now_us(), std::move(in)};
            if (auto r = co_await o.surface->input(std::move(event)); !r) co_return std::unexpected(r.error().message());
        }
        co_return Parsed{};
    }
};

using Run = std::function<Awaitable<ToolResult>(const Ctx&, Json)>;

// One tool: a spec plus a function of the JSON arguments.
class FnTool final : public contracts::DynTool {
  public:
    FnTool(Ctx ctx, std::string_view name, std::string_view description, std::string_view schema, Run run)
        : ctx_(std::move(ctx)), spec_{std::string(name), std::string(description), std::string(schema)}, run_(std::move(run)) {}
    contracts::HostToolSpec spec() const override { return spec_; }
    Awaitable<ToolResult> call(const CallCtx&, Json args) const override {
        if (!args.is_object()) return contracts::ready(std::unexpected("arguments must be an object"));
        return run_(ctx_, std::move(args));
    }

  private:
    Ctx ctx_;
    contracts::HostToolSpec spec_;
    Run run_;
};

#define LOA_TRY(var, expr)                                         \
    auto var = (expr);                                             \
    if (!var) co_return std::unexpected(std::move(var).error())

Awaitable<ToolResult> list(const Ctx& c, Json) {
    json::Array rows;
    for (const auto& l : co_await c.hub->list()) {
        if (c.scope && l.info.uri.server() != *c.scope) continue;
        const auto& i = l.info;
        rows.emplace_back(json::Object{{"uri", i.uri.as_str()}, {"name", i.name}, {"width", std::uint64_t{i.width}}, {"height", std::uint64_t{i.height}},
                                       {"mode", std::string(core::as_str(i.mode))}, {"mime", i.mime ? json::Value(*i.mime) : json::Value(nullptr)},
                                       {"server", std::string(l.origin.server())}, {"open", l.open}});
    }
    co_return pretty(std::move(rows));
}

Awaitable<ToolResult> screenshot(const Ctx& c, Json a) {
    LOA_TRY(o, co_await c.opened(a, false));
    auto png = co_await o->surface->screenshot();
    if (!png) co_return std::unexpected(png.error().message());
    const auto* b = reinterpret_cast<const std::byte*>(png->data());
    co_return ToolOutput{{contracts::ImageBlock{"image/png", std::vector<std::byte>(b, b + png->size())}}, false};
}

Awaitable<ToolResult> click(const Ctx& c, Json a) {
    LOA_TRY(x, num(a, "x"));
    LOA_TRY(y, num(a, "y"));
    const auto* count_v = a.find("count");
    const auto count = count_v && count_v->as_u64() ? *count_v->as_u64() : 1;
    if (count < 1 || count > 3) co_return std::unexpected(std::string("count must be 1, 2 or 3"));
    const auto* button_v = a.find("button");
    const std::string button = button_v && button_v->as_string() ? *button_v->as_string() : "left";
    static constexpr std::string_view BUTTONS[] = {"left", "middle", "right"};
    const auto bi = std::ranges::find(BUTTONS, button) - std::begin(BUTTONS);
    if (bi == 3) co_return std::unexpected("unknown button `" + button + "`, expected left, middle or right");
    cs::Modifiers mods;
    if (const auto* list = a.find("modifiers"); list && list->as_array())
        for (const auto& m : *list->as_array()) {
            const auto* n = m.as_string();
            bool* field = !n ? nullptr : *n == "shift" ? &mods.shift : *n == "ctrl" ? &mods.ctrl : *n == "alt" ? &mods.alt : *n == "meta" ? &mods.meta : nullptr;
            if (!field) co_return std::unexpected(std::string("modifiers must be shift, ctrl, alt or meta"));
            *field = true;
        }
    LOA_TRY(o, co_await c.opened(a, true));
    std::vector<cs::Input> inputs{cs::input::MouseMove{*x, *y}};
    for (std::uint64_t i = 0; i < count; ++i)
        for (const bool pressed : {true, false}) inputs.emplace_back(cs::input::MouseButton{*x, *y, cs::MouseButton(bi), pressed, mods});
    LOA_TRY(sent, co_await c.input(*o, std::move(inputs)));
    co_return ToolOutput::text("Clicked (" + fmt(*x) + ", " + fmt(*y) + ") on " + o->info.uri.as_str());
}

Awaitable<ToolResult> type(const Ctx& c, Json a) {
    LOA_TRY(text, str(a, "text"));
    const auto* submit = a.find("submit");
    LOA_TRY(o, co_await c.opened(a, true));
    std::vector<cs::Input> inputs{cs::input::Text{*text}};
    if (submit && submit->as_bool() && *submit->as_bool())
        for (const bool pressed : {true, false}) inputs.emplace_back(cs::input::Key{"Enter", "Enter", pressed, {}});
    LOA_TRY(sent, co_await c.input(*o, std::move(inputs)));
    const auto chars = std::ranges::count_if(*text, [](char ch) { return (static_cast<unsigned char>(ch) & 0xC0) != 0x80; });
    co_return ToolOutput::text("Typed " + std::to_string(chars) + " characters on " + o->info.uri.as_str());
}

Awaitable<ToolResult> scroll(const Ctx& c, Json a) {
    LOA_TRY(x, num(a, "x"));
    LOA_TRY(y, num(a, "y"));
    LOA_TRY(dx, num(a, "dx", 0.0F));
    LOA_TRY(dy, num(a, "dy", 0.0F));
    LOA_TRY(o, co_await c.opened(a, true));
    std::vector<cs::Input> inputs{cs::input::Scroll{*x, *y, *dx, *dy, {}}};
    LOA_TRY(sent, co_await c.input(*o, std::move(inputs)));
    co_return ToolOutput::text("Scrolled (" + fmt(*dx) + ", " + fmt(*dy) + ") at (" + fmt(*x) + ", " + fmt(*y) + ") on " + o->info.uri.as_str());
}

Awaitable<ToolResult> open_browser(const Ctx& c, Json a) {
    LOA_TRY(url, str(a, "url"));
    OpenRequest req = open_request::Url{*url};
    auto o = co_await c.hub->open(std::move(req));
    if (!o) co_return std::unexpected(o.error().msg);
    co_return pretty(json::Object{{"uri", o->info.uri.as_str()}, {"title", o->surface->info().name}, {"width", std::uint64_t{o->info.width}},
                                  {"height", std::uint64_t{o->info.height}}});
}

Awaitable<ToolResult> navigate(const Ctx& c, Json a) {
    LOA_TRY(url, str(a, "url"));
    LOA_TRY(tab, c.tab(a));
    auto info = co_await (*tab)->navigate(normalize_url(*url));
    if (!info) co_return std::unexpected(info.error().msg);
    co_return pretty(info->to_json());
}

Awaitable<ToolResult> page_text(const Ctx& c, Json a) {
    LOA_TRY(tab, c.tab(a));
    auto info = co_await (*tab)->page_info();
    if (!info) co_return std::unexpected(info.error().msg);
    auto text = co_await (*tab)->page_text();
    if (!text) co_return std::unexpected(text.error().msg);
    co_return ToolOutput::text("URL: " + info->url + "\nTitle: " + info->title + "\n\n" + *text);
}

Awaitable<ToolResult> elements(const Ctx& c, Json a) {
    LOA_TRY(tab, c.tab(a));
    auto outline = co_await (*tab)->outline();
    if (!outline) co_return std::unexpected(outline.error().msg);
    json::Array nodes;
    for (const auto& n : *outline) nodes.push_back(n.to_json());
    co_return pretty(std::move(nodes));
}

Awaitable<ToolResult> document_data(const Ctx& c, Json a) {
    LOA_TRY(uri, c.uri(a));
    const auto* q = a.find("query");
    if (!q) co_return std::unexpected(std::string("missing field `query`"));
    auto query = docs::DataQuery::from_json(*q);
    if (!query) co_return std::unexpected(query.error().msg);
    auto doc = c.hub->document(*uri);
    if (!doc) co_return std::unexpected(doc.error().msg);
    auto data = co_await (*doc)->data(std::move(*query));
    if (!data) co_return std::unexpected(data.error().msg);
    co_return pretty(*data);
}

#undef LOA_TRY

} // namespace

contracts::ToolSet tool_set(const std::shared_ptr<SurfaceHub>& hub, std::optional<std::string_view> scope) {
    const Ctx c{hub, scope ? std::optional<std::string>(*scope) : std::nullopt};
    const auto within = [&](std::string_view server) { return !scope || *scope == server; };
    struct Row {
        std::string_view name, description, schema;
        Awaitable<ToolResult> (*run)(const Ctx&, Json);
        bool enabled;
    };
    const Row rows[] = {
        {LIST, "List the surfaces open in the app (browser tabs, documents, VMs) with their uri, size and mode.", NO_ARGS, list, true},
        {SCREENSHOT, "Capture the surface as a PNG image.", URI_ARGS, screenshot, true},
        {CLICK, "Click at a point of the surface, in surface pixels.", CLICK_ARGS, click, scope != docs::SERVER_NAME},
        {TYPE, "Type text into the focused element of the surface.", TYPE_ARGS, type, scope != docs::SERVER_NAME},
        {SCROLL, "Scroll at a point of the surface. Positive dy scrolls the content down.", SCROLL_ARGS, scroll, scope != docs::SERVER_NAME},
        {OPEN_BROWSER, "Open a new browser tab at a URL. The user sees it in the Surfaces panel. Returns its surface uri.", URL_ARGS, open_browser,
         within(browser::SERVER_NAME)},
        {NAVIGATE, "Load a URL in a browser surface and wait for it. Returns the new URL and title.", NAVIGATE_ARGS, navigate, within(browser::SERVER_NAME)},
        {PAGE_TEXT, "The URL, title and readable text of the page in a browser surface.", URI_ARGS, page_text, within(browser::SERVER_NAME)},
        {ELEMENTS, "The interactive elements of the page in a browser surface (role, name and box in surface pixels), to aim clicks.", URI_ARGS,
         elements, within(browser::SERVER_NAME)},
        {DOCUMENT_DATA,
         "Structured data of a document surface. query.kind is one of: info (any file), text (PDF pages, DOCX, PPTX slides; optional page from 0), "
         "sheets (XLSX), cells (XLSX; range in A1 notation, optional sheet), outline (DOCX), slides (PPTX).",
         DATA_ARGS, document_data, within(docs::SERVER_NAME)},
    };
    contracts::ToolSet set;
    for (const auto& r : rows)
        if (r.enabled) set.add(std::make_shared<FnTool>(c, r.name, r.description, r.schema, r.run));
    return set;
}

// ---- host tools ---------------------------------------------------------------------------

Awaitable<ToolOutput> SurfaceTools::run(std::string name, Json args, std::optional<std::string> scope) const {
    const CallCtx call;
    ToolResult r = scope ? co_await tool_set(hub_, *scope).call(call, std::move(name), std::move(args)) : co_await set_.call(call, std::move(name), std::move(args));
    co_return r ? std::move(*r) : ToolOutput::error(std::move(r.error()));
}

Awaitable<std::expected<std::vector<contracts::OutputBlock>, std::string>> SurfaceTools::call_content(std::string session_id, std::string tool, std::string args) const {
    co_return co_await set_.call_content(std::move(session_id), std::move(tool), std::move(args));
}

// Text callers get screenshots as PNG files under the screenshot directory.
Awaitable<std::expected<std::string, std::string>> SurfaceTools::call(std::string session_id, std::string tool, std::string args) const {
    auto blocks = co_await call_content(std::move(session_id), std::move(tool), std::move(args));
    if (!blocks) co_return std::unexpected(std::move(blocks.error()));
    std::string out;
    for (const auto& block : *blocks) {
        if (!out.empty()) out += "\n";
        if (const auto* text = std::get_if<contracts::TextBlock>(&block)) {
            out += text->text;
            continue;
        }
        const auto& image = std::get<contracts::ImageBlock>(block);
        const auto& dir = hub_->config().screenshot_dir;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const auto path = dir / ("surface-" + std::to_string(::getpid()) + "-" + std::to_string(++shots_) + ".png");
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(image.data.data()), std::streamsize(image.data.size()));
        if (ec || !file.flush()) co_return std::unexpected("saving the screenshot to " + path.string() + ": " + std::strerror(errno));
        const auto size = image_size(std::span(reinterpret_cast<const std::uint8_t*>(image.data.data()), image.data.size()));
        out += "Screenshot" + (size ? " (" + std::to_string(size->first) + "x" + std::to_string(size->second) + ")" : std::string()) + " saved to " + path.string();
    }
    co_return out;
}

// ---- the loopback MCP endpoint ------------------------------------------------------------

namespace {

constexpr std::array<std::string_view, 3> SERVERS = {browser::SERVER_NAME, docs::SERVER_NAME, vnc::SERVER_NAME};
constexpr std::int64_t RESOURCE_NOT_FOUND = -32002, INTERNAL_ERROR = -32603;

json::Value reply(const json::Value& id, json::Value result) { return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}; }
json::Value failure(const json::Value& id, std::int64_t code, std::string message) {
    return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"error", json::Object{{"code", code}, {"message", std::move(message)}}}};
}

json::Value resource(const cs::SurfaceInfo& info) {
    json::Object meta{{"width", std::uint64_t{info.width}}, {"height", std::uint64_t{info.height}}, {"mode", std::string(core::as_str(info.mode))}};
    json::Object out{{"uri", info.uri.as_str()}, {"name", info.name}, {"_meta", json::Object{{"omp/surface", std::move(meta)}}}};
    if (info.mime) out.emplace_back("mimeType", *info.mime);
    return out;
}

// One built-in server: its scoped tools plus its surfaces as resources.
struct Scoped {
    mcp::ToolSetMcp tools;
    std::shared_ptr<SurfaceHub> hub;
    std::string scope;

    Awaitable<json::Value> read(json::Value id, std::string requested) const { // a document's file or a pixel surface's picture
        auto uri = cs::SurfaceUri::parse(requested);
        if (!uri || uri->server() != scope) co_return failure(id, RESOURCE_NOT_FOUND, requested);
        OpenRequest req = open_request::Uri{*uri};
        auto opened = co_await hub->open(std::move(req));
        if (!opened) co_return failure(id, RESOURCE_NOT_FOUND, requested);
        std::string mime = "image/png";
        cs::Bytes data;
        if (opened->info.mode == cs::SurfaceMode::Document) {
            auto doc = co_await opened->surface->document();
            if (!doc) co_return failure(id, INTERNAL_ERROR, doc.error().message());
            mime = std::move(doc->mime);
            data = std::move(doc->data);
        } else {
            auto png = co_await opened->surface->screenshot();
            if (!png) co_return failure(id, INTERNAL_ERROR, png.error().message());
            data = std::move(*png);
        }
        json::Object contents{{"uri", requested}, {"mimeType", std::move(mime)}, {"blob", core::base64::encode(data)}};
        co_return reply(id, json::Object{{"contents", json::Array{std::move(contents)}}});
    }

    Awaitable<json::Value> handle(json::Value message) const {
        const std::string method = *message.find("method")->as_string();
        const json::Value id = *message.find("id");
        if (method == "resources/list") {
            json::Array out;
            for (const auto& l : co_await hub->list())
                if (l.info.uri.server() == scope) out.push_back(resource(l.info));
            co_return reply(id, json::Object{{"resources", std::move(out)}});
        }
        if (method == "resources/read") {
            const auto* params = message.find("params");
            const auto* uri = params ? params->find("uri") : nullptr;
            co_return co_await read(id, uri && uri->as_string() ? *uri->as_string() : std::string());
        }
        mcp::McpLifecycle lifecycle; // each POST stands alone: `initialize` opens the session, the rest run inside one
        if (method != "initialize") lifecycle.phase = mcp::McpLifecycle::Phase::Session;
        auto answer = co_await tools.handle(std::move(message), CallCtx{}, lifecycle);
        json::Value out = answer ? std::move(*answer) : failure(id, INTERNAL_ERROR, "no answer");
        if (auto* result = method == "initialize" ? const_cast<json::Value*>(out.find("result")) : nullptr) // also declare resources
            if (auto* caps = const_cast<json::Value*>(result->find("capabilities"))) caps->set("resources", json::Object{});
        co_return out;
    }
};

} // namespace

struct McpEndpoint::Server {
    std::unique_ptr<mcp::detail::HttpServer> http;
};

McpEndpoint::~McpEndpoint() = default;

Awaitable<Result<std::shared_ptr<McpEndpoint>>> McpEndpoint::start(std::shared_ptr<SurfaceHub> hub) {
    using mcp::detail::HttpResponse;
    const auto ex = co_await asio::this_coro::executor;
    std::shared_ptr<McpEndpoint> endpoint(new McpEndpoint());
    endpoint->token_ = runtime::text::random_hex(24);
    std::vector<std::pair<std::string, Scoped>> routes;
    for (const auto scope : SERVERS)
        routes.emplace_back("/" + std::string(scope), Scoped{mcp::ToolSetMcp(tool_set(hub, scope), std::string(SERVER_PREFIX) + std::string(scope)), hub, std::string(scope)});
    auto serve = [routes = std::move(routes), expected = "Bearer " + endpoint->token_, ex](const mcp::detail::HttpRequest& req) {
        const auto* auth = req.header("Authorization");
        if (!auth || *auth != expected) return HttpResponse{.status = 401};
        const auto route = std::ranges::find_if(routes, [&](const auto& r) { return r.first == req.path; });
        if (route == routes.end()) return HttpResponse{.status = 404};
        if (req.method == "DELETE") return HttpResponse{};
        if (req.method != "POST") return HttpResponse{.status = 405, .headers = {{"Allow", "POST, DELETE"}}};
        auto message = json::parse(req.body);
        if (!message) return HttpResponse{.status = 400, .body = json::dump(failure(nullptr, -32700, "Parse error")), .content_type = "application/json"};
        const auto* method = message->find("method");
        if (!method || !method->as_string() || !message->find("id")) return HttpResponse{.status = 202}; // notifications
        HttpResponse res{.content_type = "application/json"};
        if (*method->as_string() == "initialize") res.headers.emplace_back("Mcp-Session-Id", runtime::text::random_hex(16));
        const json::Value id = *message->find("id");
        try {
            res.body = json::dump(asio::co_spawn(ex, route->second.handle(std::move(*message)), asio::use_future).get());
        } catch (const std::exception& e) {
            res.body = json::dump(failure(id, INTERNAL_ERROR, e.what()));
        }
        return res;
    };
    auto http = mcp::detail::HttpServer::start("127.0.0.1", 0, std::move(serve));
    if (!http) co_return fail(Errc::io, "cannot bind 127.0.0.1:0: " + http.error());
    endpoint->base_ = "http://127.0.0.1:" + std::to_string((*http)->port());
    endpoint->server_ = std::make_unique<Server>(Server{std::move(*http)});
    co_return endpoint;
}

std::string McpEndpoint::url(std::string_view server) const { return base_ + "/" + std::string(server); }

std::vector<contracts::McpServerSpec> McpEndpoint::specs() const {
    std::vector<contracts::McpServerSpec> out;
    for (const auto server : SERVERS)
        out.push_back({std::string(SERVER_PREFIX) + std::string(server), contracts::McpHttp{url(server), {{"Authorization", "Bearer " + token_}}}});
    return out;
}

} // namespace loa::surfaces
