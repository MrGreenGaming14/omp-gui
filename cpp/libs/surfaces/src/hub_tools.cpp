// The agent's surface tools and the loopback MCP endpoint.

#include <algorithm>
#include <charconv>

#include "loa/core/base64.hpp"
#include "loa/core/schema.hpp"
#include "loa/mcp/mcp.hpp"
#include "loa/mcp/server.hpp"
#include "loa/runtime/text.hpp"
#include "loa/runtime/time.hpp"
#include "loa/surfaces/hub.hpp"

namespace loa::surfaces {

namespace json = runtime::json;
using contracts::CallCtx;
using contracts::Json;
using contracts::ToolOutput;
using ToolResult = Result<ToolOutput>;

namespace {

// ---- arguments ----------------------------------------------------------------------------

std::unexpected<Error> bad(std::string why) { return fail(Errc::invalid_argument, std::move(why)); }

Result<std::string> str(const Json& a, std::string_view key) {
    const auto* v = a.find(key);
    if (!v || !v->as_string()) return bad("missing string field `" + std::string(key) + "`");
    return *v->as_string();
}

Result<float> num(const Json& a, std::string_view key, std::optional<float> fallback = std::nullopt) {
    const auto* v = a.find(key);
    if ((!v || v->is_null()) && fallback) return *fallback;
    if (!v || !v->as_f64()) return bad("missing number field `" + std::string(key) + "`");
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

    Result<cs::SurfaceUri> uri(const Json& a) const {
        auto text = str(a, "uri");
        if (!text) return std::unexpected(text.error());
        auto uri = cs::SurfaceUri::parse(*text);
        if (!uri) return std::unexpected(uri.error());
        if (scope && uri->server() != *scope) return bad(uri->as_str() + " isn't a " + *scope + " surface");
        return std::move(*uri);
    }
    Result<Opened> opened(const Json& a, bool pixel) const {
        auto u = uri(a);
        if (!u) return std::unexpected(u.error());
        auto o = hub->open(open_request::Uri{std::move(*u)});
        if (!o) return o;
        if (pixel && o->info.mode == cs::SurfaceMode::Document)
            return bad(o->info.uri.as_str() + " is a document; read it with " + std::string(DOCUMENT_DATA) + " or " + std::string(SCREENSHOT));
        return o;
    }
    Result<std::shared_ptr<browser::Tab>> tab(const Json& a) const {
        auto u = uri(a);
        if (!u) return std::unexpected(u.error());
        return hub->tab(*u);
    }
    Result<> input(const Opened& o, std::vector<cs::Input> inputs) const {
        for (auto& in : inputs) {
            cs::InputEvent event{hub->next_tool_input_seq(), runtime::time::now_us(), std::move(in)};
            if (auto r = o.surface->input(std::move(event)); !r) return r;
        }
        return {};
    }
};

#define LOA_TRY(var, expr)                                         \
    auto var = (expr);                                             \
    if (!var) return std::unexpected(std::move(var).error())

ToolResult list(const Ctx& c, const Json&) {
    json::Array rows;
    for (const auto& l : c.hub->list()) {
        if (c.scope && l.info.uri.server() != *c.scope) continue;
        const auto& i = l.info;
        rows.emplace_back(json::Object{{"uri", i.uri.as_str()}, {"name", i.name}, {"width", std::uint64_t{i.width}}, {"height", std::uint64_t{i.height}},
                                       {"mode", std::string(core::as_str(i.mode))}, {"mime", i.mime ? json::Value(*i.mime) : json::Value(nullptr)},
                                       {"server", std::string(l.origin.server())}, {"open", l.open}});
    }
    return pretty(std::move(rows));
}

ToolResult screenshot(const Ctx& c, const Json& a) {
    LOA_TRY(o, c.opened(a, false));
    auto png = o->surface->screenshot();
    if (!png) return std::unexpected(png.error());
    const auto* b = reinterpret_cast<const std::byte*>(png->data());
    return ToolOutput{{contracts::ImageBlock{"image/png", std::vector<std::byte>(b, b + png->size())}}, false};
}

ToolResult click(const Ctx& c, const Json& a) {
    LOA_TRY(x, num(a, "x"));
    LOA_TRY(y, num(a, "y"));
    const auto* count_v = a.find("count");
    const auto count = count_v && count_v->as_u64() ? *count_v->as_u64() : 1;
    if (count < 1 || count > 3) return bad("count must be 1, 2 or 3");
    const auto* button_v = a.find("button");
    const std::string button = button_v && button_v->as_string() ? *button_v->as_string() : "left";
    static constexpr std::string_view BUTTONS[] = {"left", "middle", "right"};
    const auto bi = std::ranges::find(BUTTONS, button) - std::begin(BUTTONS);
    if (bi == 3) return bad("unknown button `" + button + "`, expected left, middle or right");
    cs::Modifiers mods;
    if (const auto* list = a.find("modifiers"); list && list->as_array())
        for (const auto& m : *list->as_array()) {
            const auto* n = m.as_string();
            bool* field = !n ? nullptr : *n == "shift" ? &mods.shift : *n == "ctrl" ? &mods.ctrl : *n == "alt" ? &mods.alt : *n == "meta" ? &mods.meta : nullptr;
            if (!field) return bad("modifiers must be shift, ctrl, alt or meta");
            *field = true;
        }
    LOA_TRY(o, c.opened(a, true));
    std::vector<cs::Input> inputs{cs::input::MouseMove{*x, *y}};
    for (std::uint64_t i = 0; i < count; ++i)
        for (const bool pressed : {true, false}) inputs.emplace_back(cs::input::MouseButton{*x, *y, cs::MouseButton(bi), pressed, mods});
    LOA_TRY(sent, c.input(*o, std::move(inputs)));
    return ToolOutput::text("Clicked (" + fmt(*x) + ", " + fmt(*y) + ") on " + o->info.uri.as_str());
}

ToolResult type(const Ctx& c, const Json& a) {
    LOA_TRY(text, str(a, "text"));
    const auto* submit = a.find("submit");
    LOA_TRY(o, c.opened(a, true));
    std::vector<cs::Input> inputs{cs::input::Text{*text}};
    if (submit && submit->as_bool() && *submit->as_bool())
        for (const bool pressed : {true, false}) inputs.emplace_back(cs::input::Key{"Enter", "Enter", pressed, {}});
    LOA_TRY(sent, c.input(*o, std::move(inputs)));
    const auto chars = std::ranges::count_if(*text, [](char ch) { return (static_cast<unsigned char>(ch) & 0xC0) != 0x80; });
    return ToolOutput::text("Typed " + std::to_string(chars) + " characters on " + o->info.uri.as_str());
}

ToolResult scroll(const Ctx& c, const Json& a) {
    LOA_TRY(x, num(a, "x"));
    LOA_TRY(y, num(a, "y"));
    LOA_TRY(dx, num(a, "dx", 0.0F));
    LOA_TRY(dy, num(a, "dy", 0.0F));
    LOA_TRY(o, c.opened(a, true));
    std::vector<cs::Input> inputs{cs::input::Scroll{*x, *y, *dx, *dy, {}}};
    LOA_TRY(sent, c.input(*o, std::move(inputs)));
    return ToolOutput::text("Scrolled (" + fmt(*dx) + ", " + fmt(*dy) + ") at (" + fmt(*x) + ", " + fmt(*y) + ") on " + o->info.uri.as_str());
}

ToolResult open_browser(const Ctx& c, const Json& a) {
    LOA_TRY(url, str(a, "url"));
    auto o = c.hub->open(open_request::Url{*url});
    if (!o) return std::unexpected(o.error());
    return pretty(json::Object{{"uri", o->info.uri.as_str()}, {"title", o->surface->info().name}, {"width", std::uint64_t{o->info.width}},
                                  {"height", std::uint64_t{o->info.height}}});
}

ToolResult navigate(const Ctx& c, const Json& a) {
    LOA_TRY(url, str(a, "url"));
    LOA_TRY(tab, c.tab(a));
    auto info = (*tab)->navigate(normalize_url(*url));
    if (!info) return std::unexpected(info.error());
    return pretty(info->to_json());
}

ToolResult page_text(const Ctx& c, const Json& a) {
    LOA_TRY(tab, c.tab(a));
    auto info = (*tab)->page_info();
    if (!info) return std::unexpected(info.error());
    auto text = (*tab)->page_text();
    if (!text) return std::unexpected(text.error());
    return ToolOutput::text("URL: " + info->url + "\nTitle: " + info->title + "\n\n" + *text);
}

ToolResult elements(const Ctx& c, const Json& a) {
    LOA_TRY(tab, c.tab(a));
    auto outline = (*tab)->outline();
    if (!outline) return std::unexpected(outline.error());
    json::Array nodes;
    for (const auto& n : *outline) nodes.push_back(n.to_json());
    return pretty(std::move(nodes));
}

ToolResult document_data(const Ctx& c, const Json& a) {
    LOA_TRY(uri, c.uri(a));
    const auto* q = a.find("query");
    if (!q) return bad("missing field `query`");
    auto query = docs::DataQuery::from_json(*q);
    if (!query) return std::unexpected(query.error());
    auto doc = c.hub->document(*uri);
    if (!doc) return std::unexpected(doc.error());
    auto data = (*doc)->answer(*query);
    if (!data) return std::unexpected(data.error());
    return pretty(*data);
}

#undef LOA_TRY

} // namespace

std::vector<contracts::ToolSpec> tools(const std::shared_ptr<SurfaceHub>& hub, std::optional<std::string_view> scope) {
    const Ctx c{hub, scope ? std::optional<std::string>(*scope) : std::nullopt};
    const auto within = [&](std::string_view server) { return !scope || *scope == server; };
    struct Row {
        std::string_view name, description, schema;
        ToolResult (*run)(const Ctx&, const Json&);
        bool enabled;
        bool read_only;
    };
    const Row rows[] = {
        {LIST, "List the surfaces open in the app (browser tabs, documents, VMs) with their uri, size and mode.", NO_ARGS, list, true, true},
        {SCREENSHOT, "Capture the surface as a PNG image.", URI_ARGS, screenshot, true, true},
        {CLICK, "Click at a point of the surface, in surface pixels.", CLICK_ARGS, click, scope != docs::SERVER_NAME, false},
        {TYPE, "Type text into the focused element of the surface.", TYPE_ARGS, type, scope != docs::SERVER_NAME, false},
        {SCROLL, "Scroll at a point of the surface. Positive dy scrolls the content down.", SCROLL_ARGS, scroll, scope != docs::SERVER_NAME, false},
        {OPEN_BROWSER, "Open a new browser tab at a URL. The user sees it in the Surfaces panel. Returns its surface uri.", URL_ARGS, open_browser,
         within(browser::SERVER_NAME), false},
        {NAVIGATE, "Load a URL in a browser surface and wait for it. Returns the new URL and title.", NAVIGATE_ARGS, navigate, within(browser::SERVER_NAME), false},
        {PAGE_TEXT, "The URL, title and readable text of the page in a browser surface.", URI_ARGS, page_text, within(browser::SERVER_NAME), true},
        {ELEMENTS, "The interactive elements of the page in a browser surface (role, name and box in surface pixels), to aim clicks.", URI_ARGS,
         elements, within(browser::SERVER_NAME), true},
        {DOCUMENT_DATA,
         "Structured data of a document surface. query.kind is one of: info (any file), text (PDF pages, DOCX, PPTX slides; optional page from 0), "
         "sheets (XLSX), cells (XLSX; range in A1 notation, optional sheet), outline (DOCX), slides (PPTX).",
         DATA_ARGS, document_data, within(docs::SERVER_NAME), true},
    };
    std::vector<contracts::ToolSpec> out;
    for (const auto& r : rows)
        if (r.enabled)
            out.push_back({.name = std::string(r.name),
                           .description = std::string(r.description),
                           .input_schema = std::string(r.schema),
                           .read_only = r.read_only,
                           .run = [c, run = r.run](const CallCtx&, const Json& args) -> ToolResult {
                               if (!args.is_object()) return bad("arguments must be an object");
                               return run(c, args);
                           }});
    return out;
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

    json::Value read(const json::Value& id, const std::string& requested) const { // a document's file or a pixel surface's picture
        auto uri = cs::SurfaceUri::parse(requested);
        if (!uri || uri->server() != scope) return failure(id, RESOURCE_NOT_FOUND, requested);
        auto opened = hub->open(open_request::Uri{*uri});
        if (!opened) return failure(id, RESOURCE_NOT_FOUND, requested);
        std::string mime = "image/png";
        cs::Bytes data;
        if (opened->info.mode == cs::SurfaceMode::Document) {
            auto doc = opened->surface->document();
            if (!doc) return failure(id, INTERNAL_ERROR, doc.error().msg);
            mime = std::move(doc->mime);
            data = std::move(doc->data);
        } else {
            auto png = opened->surface->screenshot();
            if (!png) return failure(id, INTERNAL_ERROR, png.error().msg);
            data = std::move(*png);
        }
        json::Object contents{{"uri", requested}, {"mimeType", std::move(mime)}, {"blob", core::base64::encode(data)}};
        return reply(id, json::Object{{"contents", json::Array{std::move(contents)}}});
    }

    json::Value handle(const json::Value& message) const {
        const std::string method = *message.find("method")->as_string();
        const json::Value id = *message.find("id");
        if (method == "resources/list") {
            json::Array out;
            for (const auto& l : hub->list())
                if (l.info.uri.server() == scope) out.push_back(resource(l.info));
            return reply(id, json::Object{{"resources", std::move(out)}});
        }
        if (method == "resources/read") {
            const auto* params = message.find("params");
            const auto* uri = params ? params->find("uri") : nullptr;
            return read(id, uri && uri->as_string() ? *uri->as_string() : std::string());
        }
        mcp::McpLifecycle lifecycle; // each POST stands alone: `initialize` opens the session, the rest run inside one
        if (method != "initialize") lifecycle.phase = mcp::McpLifecycle::Phase::Session;
        auto answer = tools.handle(message, CallCtx{}, lifecycle);
        json::Value out = answer ? std::move(*answer) : failure(id, INTERNAL_ERROR, "no answer");
        if (auto* result = method == "initialize" ? const_cast<json::Value*>(out.find("result")) : nullptr) // also declare resources
            if (auto* caps = const_cast<json::Value*>(result->find("capabilities"))) caps->set("resources", json::Object{});
        return out;
    }
};

} // namespace

struct McpEndpoint::Server {
    std::unique_ptr<mcp::HttpServer> http;
};

McpEndpoint::~McpEndpoint() = default;

Result<std::shared_ptr<McpEndpoint>> McpEndpoint::start(std::shared_ptr<SurfaceHub> hub) {
    using mcp::HttpResponse;
    std::shared_ptr<McpEndpoint> endpoint(new McpEndpoint());
    endpoint->token_ = runtime::text::random_hex(24);
    std::vector<std::pair<std::string, Scoped>> routes;
    for (const auto scope : SERVERS)
        routes.emplace_back("/" + std::string(scope), Scoped{mcp::ToolSetMcp(tools(hub, scope), std::string(SERVER_PREFIX) + std::string(scope)), hub, std::string(scope)});
    auto serve = [routes = std::move(routes), expected = "Bearer " + endpoint->token_](const mcp::HttpRequest& req) {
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
            res.body = json::dump(route->second.handle(*message));
        } catch (const std::exception& e) {
            res.body = json::dump(failure(id, INTERNAL_ERROR, e.what()));
        }
        return res;
    };
    auto http = mcp::HttpServer::start("127.0.0.1", 0, std::move(serve));
    if (!http) return std::unexpected(http.error());
    endpoint->base_ = "http://127.0.0.1:" + std::to_string((*http)->port());
    endpoint->server_ = std::make_unique<Server>(Server{std::move(*http)});
    return endpoint;
}

std::string McpEndpoint::url(std::string_view server) const { return base_ + "/" + std::string(server); }

std::vector<contracts::McpServerSpec> McpEndpoint::specs() const {
    std::vector<contracts::McpServerSpec> out;
    for (const auto server : SERVERS)
        out.push_back({std::string(SERVER_PREFIX) + std::string(server), contracts::McpHttp{url(server), {{"Authorization", "Bearer " + token_}}}});
    return out;
}

} // namespace loa::surfaces
