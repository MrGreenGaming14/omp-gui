#include "loa/surfaces/hub.hpp"

#include <asio.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel.hpp>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fstream>

#include "loa/contracts/surface_channel.hpp"
#include "loa/core/schema.hpp"
#include "loa/mcp/host_tools.hpp"
#include "loa/mcp/manager.hpp"
#include "loa/mcp/tool_filter.hpp"
#include "loa/mcp/toolkit.hpp"
#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/time.hpp"

namespace loa::surfaces {

namespace json = runtime::json;
namespace log = runtime::log;

namespace {

constexpr std::string_view LOG = "loa_surfaces::hub";
constexpr std::string_view META_KEY = "omp/surface";

std::string_view trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n\f\v");
    return first == std::string_view::npos ? std::string_view() : s.substr(first, s.find_last_not_of(" \t\r\n\f\v") - first + 1);
}

CaptureMode mode_of(const browser::BrowserServer& server) {
    return std::holds_alternative<browser::Screencast>(server.config().capture) ? CaptureMode::Screencast : CaptureMode::VirtualDisplay;
}

std::unexpected<Error> not_found(const cs::SurfaceUri& uri) { return fail(Errc::not_found, "no surface " + uri.as_str()); }

// A surface an MCP server declares as a resource: geometry from `_meta."omp/surface"`, else a guess.
cs::SurfaceInfo declared_info(cs::SurfaceUri uri, const mcp::model::Resource& resource) {
    const auto* meta = resource.raw.find("_meta");
    const auto* m = meta ? meta->find(META_KEY) : nullptr;
    const auto u32 = [&](std::string_view key) -> std::optional<std::uint32_t> {
        const auto* v = m ? m->find(key) : nullptr;
        if (!v || !v->as_u64() || *v->as_u64() > UINT32_MAX) return std::nullopt;
        return std::uint32_t(*v->as_u64());
    };
    const auto* mode_text = m ? m->find("mode") : nullptr;
    const auto mode = mode_text && mode_text->as_string() ? core::parse<cs::SurfaceMode>(*mode_text->as_string()) : std::nullopt;
    const auto* name = resource.raw.find("name");
    const auto* title = resource.raw.find("title");
    if (u32("width") && u32("height") && mode && name && name->as_string())
        return {std::move(uri), *name->as_string(), *u32("width"), *u32("height"), *mode, resource.mime_type};
    return {std::move(uri), title && title->as_string() ? *title->as_string() : resource.name, 0, 0,
            resource.mime_type ? cs::SurfaceMode::Document : cs::SurfaceMode::Pixel, resource.mime_type};
}

// ---- MCP-declared surfaces ----------------------------------------------------------------

// A pixel surface an MCP server serves through its surface tools: screenshots polled while
// viewed (and right after input), input as clicks, scrolls and typing.
class McpSurface final : public cs::Surface {
  public:
    McpSurface(mcp::Manager manager, std::string server, cs::SurfaceInfo info, const asio::any_io_executor& ex)
        : s_(std::make_shared<Shared>(std::move(manager), std::move(server), std::move(info), ex)) {
        if (s_->info.mode == cs::SurfaceMode::Pixel) asio::co_spawn(s_->strand, poll(s_), asio::detached);
    }
    ~McpSurface() override {
        s_->stopped = true;
        s_->wake();
    }
    cs::SurfaceInfo info() const override {
        std::lock_guard lock(s_->mutex);
        return s_->info;
    }
    cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override {
        if (s_->info.mode != cs::SurfaceMode::Pixel) return std::unexpected(cs::SurfaceError::mode(s_->info.uri, s_->info.mode));
        auto rx = s_->feed.subscribe();
        s_->wake();
        return rx;
    }
    Awaitable<cs::Result<void>> request_keyframe() override {
        s_->wake();
        co_return cs::Result<void>{};
    }
    Awaitable<cs::Result<void>> input(cs::InputEvent event) override;
    Awaitable<cs::Result<cs::Document>> document() override;
    Awaitable<cs::Result<cs::Bytes>> screenshot() override { co_return co_await shot(s_); }

  private:
    struct Shared {
        Shared(mcp::Manager m, std::string srv, cs::SurfaceInfo i, const asio::any_io_executor& ex)
            : manager(std::move(m)), server(std::move(srv)), info(std::move(i)), feed(ex, 4), strand(asio::make_strand(ex)), signal(strand, 1), timer(strand) {}
        void wake() { asio::post(strand, [this] { signal.try_send(asio::error_code{}); }); }
        mcp::Manager manager;
        std::string server;
        std::mutex mutex;
        cs::SurfaceInfo info;
        std::optional<cs::MouseButton> press;
        FrameFeed feed;
        std::atomic<std::uint64_t> input_done{0};
        asio::strand<asio::any_io_executor> strand;
        asio::experimental::channel<void(asio::error_code)> signal;
        asio::steady_timer timer;
        std::atomic<bool> stopped{false};
    };

    static Awaitable<cs::Result<contracts::ToolOutput>> call(std::shared_ptr<Shared> s, std::string tool, json::Object args) {
        auto r = co_await runtime::offload([m = s->manager, srv = s->server, tool, args = std::move(args)]() mutable {
            return m.call_tool(srv, tool, std::move(args), mcp::AllowAll{});
        });
        if (!r) co_return std::unexpected(cs::SurfaceError::backend(r.error().to_string()));
        auto out = mcp::host_tools::to_output(*r);
        if (out.is_error) co_return std::unexpected(cs::SurfaceError::backend(tool + " on " + s->server + ": " + out.joined_text()));
        co_return out;
    }

    static Awaitable<cs::Result<cs::Bytes>> shot(std::shared_ptr<Shared> s) {
        json::Object args{{"uri", s->info.uri.as_str()}};
        auto out = co_await call(s, std::string(SCREENSHOT), std::move(args));
        if (!out) co_return std::unexpected(out.error());
        for (const auto& block : out->blocks)
            if (const auto* image = std::get_if<contracts::ImageBlock>(&block)) {
                const auto* b = reinterpret_cast<const std::uint8_t*>(image->data.data());
                co_return cs::Bytes(b, b + image->data.size());
            }
        co_return std::unexpected(cs::SurfaceError::backend(std::string(SCREENSHOT) + " returned no image"));
    }

    static asio::awaitable<void> poll(std::weak_ptr<Shared> weak) {
        using namespace asio::experimental::awaitable_operators;
        for (;;) {
            auto s = weak.lock();
            if (!s || s->stopped) co_return;
            if (s->feed.viewers() > 0) {
                const auto seq = s->input_done.load();
                auto png = co_await shot(s);
                const auto size = png ? image_size(*png) : fail(Errc::io, png.error().message());
                if (size) {
                    {
                        std::lock_guard lock(s->mutex);
                        std::tie(s->info.width, s->info.height) = *size;
                    }
                    s->feed.publish({0, runtime::time::now_us(), seq, size->first, size->second, {0, 0, size->first, size->second}, cs::Encoding::Png, true, std::move(*png)});
                } else {
                    log::debug(LOG, "mcp surface screenshot from " + s->server + ": " + size.error().msg);
                }
            }
            s->timer.expires_after(std::chrono::milliseconds(500));
            co_await (s->signal.async_receive(asio::as_tuple(asio::use_awaitable)) || s->timer.async_wait(asio::as_tuple(asio::use_awaitable)));
        }
    }

    std::shared_ptr<Shared> s_;
};

Awaitable<cs::Result<void>> McpSurface::input(cs::InputEvent event) {
    auto s = s_;
    if (s->info.mode != cs::SurfaceMode::Pixel) co_return std::unexpected(cs::SurfaceError::mode(s->info.uri, s->info.mode));
    json::Object args{{"uri", s->info.uri.as_str()}};
    std::string tool;
    if (const auto* b = std::get_if<cs::input::MouseButton>(&event.input)) { // a press then a release of one button is a click
        std::lock_guard lock(s->mutex);
        if (b->pressed || std::exchange(s->press, std::nullopt) != b->button) {
            if (b->pressed) s->press = b->button;
            co_return cs::Result<void>{};
        }
    }
    if (const auto* b = std::get_if<cs::input::MouseButton>(&event.input)) {
        static constexpr const char* NAMES[] = {"left", "middle", "right"};
        if (b->button > cs::MouseButton::Right) co_return std::unexpected(cs::SurfaceError::backend(std::string(CLICK) + " takes left, middle and right clicks"));
        json::Array mods;
        for (const auto& [on, name] : {std::pair{b->modifiers.shift, "shift"}, {b->modifiers.ctrl, "ctrl"}, {b->modifiers.alt, "alt"}, {b->modifiers.meta, "meta"}})
            if (on) mods.emplace_back(name);
        tool = CLICK;
        args.insert(args.end(), {{"x", double(b->x)}, {"y", double(b->y)}, {"button", NAMES[std::size_t(b->button)]}});
        args.emplace_back("modifiers", std::move(mods));
    } else if (const auto* sc = std::get_if<cs::input::Scroll>(&event.input)) {
        tool = SCROLL;
        args.insert(args.end(), {{"x", double(sc->x)}, {"y", double(sc->y)}, {"dx", double(sc->dx)}, {"dy", double(sc->dy)}});
    } else if (const auto* t = std::get_if<cs::input::Text>(&event.input)) {
        tool = TYPE;
        args.emplace_back("text", t->text);
    } else if (const auto* k = std::get_if<cs::input::Key>(&event.input); k && k->pressed && k->key == "Enter") {
        tool = TYPE;
        args.insert(args.end(), {{"text", ""}, {"submit", true}});
    } else {
        co_return cs::Result<void>{};
    }
    if (auto done = co_await call(s, tool, std::move(args)); !done) co_return std::unexpected(done.error());
    for (auto seen = s->input_done.load(); seen < event.seq && !s->input_done.compare_exchange_weak(seen, event.seq);) {}
    s->wake();
    co_return cs::Result<void>{};
}

Awaitable<cs::Result<cs::Document>> McpSurface::document() {
    const auto info = this->info();
    if (info.mode != cs::SurfaceMode::Document) co_return std::unexpected(cs::SurfaceError::mode(info.uri, info.mode));
    auto read = co_await runtime::offload([m = s_->manager, srv = s_->server, uri = info.uri.as_str()] { return m.read_resource(srv, uri); });
    if (!read) co_return std::unexpected(cs::SurfaceError::backend(read.error().to_string()));
    for (const auto& contents : *read) {
        std::optional<std::string> mime;
        cs::Bytes data;
        if (const auto* blob = std::get_if<mcp::model::BlobResourceContents>(&contents)) {
            auto decoded = mcp::image(blob->blob, "");
            if (!decoded) continue;
            const auto& d = std::get<contracts::ImageBlock>(*decoded).data;
            data.assign(reinterpret_cast<const std::uint8_t*>(d.data()), reinterpret_cast<const std::uint8_t*>(d.data()) + d.size());
            mime = blob->mime_type;
        } else {
            const auto& text = std::get<mcp::model::TextResourceContents>(contents);
            data.assign(text.text.begin(), text.text.end());
            mime = text.mime_type;
        }
        co_return cs::Document{info.name, mime.value_or(info.mime.value_or("application/octet-stream")), std::move(data)};
    }
    co_return std::unexpected(cs::SurfaceError::backend(info.uri.as_str() + " has no contents"));
}

} // namespace

class McpDeclared {
  public:
    std::mutex mutex;
    std::map<std::string, std::vector<cs::SurfaceInfo>> declared;
    std::optional<mcp::Manager> manager;
};

// The browser server for the chosen capture mode, started on first use and restarted when the
// capture changes while no tab is open.
class BrowserProvider {
  public:
    BrowserProvider(const HubConfig& c) : config_(c.browser), display_(c.virtual_display), capture_(c.capture) {}

    CaptureMode capture() const {
        std::lock_guard lock(mutex_);
        return capture_;
    }
    Result<void> set_capture(CaptureMode mode) {
        if (const auto* why = std::get_if<std::string>(&display_); mode == CaptureMode::VirtualDisplay && why)
            return fail(Errc::unsupported, "virtual display unavailable: " + *why);
        std::lock_guard lock(mutex_);
        capture_ = mode;
        return {};
    }
    bool pending() const {
        std::lock_guard lock(mutex_);
        return server_ && mode_of(*server_) != capture_ && !server_->tabs().empty();
    }
    std::shared_ptr<browser::BrowserServer> current() const {
        std::lock_guard lock(mutex_);
        return server_;
    }
    Awaitable<Result<std::shared_ptr<browser::BrowserServer>>> server();
    Awaitable<void> shutdown() {
        std::shared_ptr<browser::BrowserServer> server;
        {
            std::lock_guard lock(mutex_);
            server = std::exchange(server_, nullptr);
        }
        if (server)
            if (auto r = co_await server->shutdown(); !r) log::warn(LOG, "stopping the browser: " + r.error().msg);
    }

  private:
    std::optional<browser::BrowserConfig> config_;
    std::variant<std::string, std::pair<Path, Path>> display_;
    mutable std::mutex mutex_;
    CaptureMode capture_;
    std::shared_ptr<browser::BrowserServer> server_;
};

Awaitable<Result<std::shared_ptr<browser::BrowserServer>>> BrowserProvider::server() {
    const CaptureMode mode = capture();
    if (auto running = current()) {
        if (mode_of(*running) == mode || !running->tabs().empty()) co_return running;
        if (auto r = co_await running->shutdown(); !r) log::warn(LOG, "stopping the browser to switch its capture: " + r.error().msg);
        std::lock_guard lock(mutex_);
        if (server_ == running) server_.reset();
    }
    if (!config_) co_return fail(Errc::unsupported, "no Chrome or Chromium found");
    auto config = *config_;
    if (mode == CaptureMode::VirtualDisplay) {
        const auto* setup = std::get_if<std::pair<Path, Path>>(&display_);
        if (!setup) co_return fail(Errc::unsupported, "virtual display unavailable: " + std::get<std::string>(display_));
        config.executable = setup->second;
        config.capture = browser::VirtualDisplayConfig{setup->first};
    }
    if (config.profile_root) {
        std::error_code ec;
        std::filesystem::create_directories(*config.profile_root, ec);
        if (ec) co_return fail(Errc::io, "creating " + config.profile_root->string() + ": " + ec.message());
    }
    auto launched = co_await browser::BrowserServer::launch(std::move(config));
    if (!launched) co_return std::unexpected(launched.error());
    std::lock_guard lock(mutex_);
    server_ = *launched;
    co_return std::move(*launched);
}

struct SurfaceHub::Passwords {
    std::mutex mutex;
    std::map<std::string, std::string, std::less<>> by_endpoint;
};

HubConfig HubConfig::discover(const Path& state_dir) {
    HubConfig config;
    if (auto b = browser::BrowserConfig::discover()) {
        b->profile_root = state_dir / "browser";
        b->sandbox = user_namespaces();
        config.browser = std::move(*b);
    }
    config.fonts = docs::Fonts::system();
    config.screenshot_dir = state_dir / "screenshots";
#ifdef LOA_SURFACES_REMOTE_VIDEO
    config.ffmpeg = video::FfmpegConfig::discover();
#endif
#if defined(__linux__)
    const char* path = std::getenv("PATH");
    const auto path_var = path ? std::optional<std::string_view>(path) : std::nullopt;
    auto xvfb = browser::find_xvfb(path_var);
    auto chrome = browser::find_chrome(path_var, runtime::fs::home(), true);
    if (!xvfb) config.virtual_display = std::string("Xvfb isn't installed (install the xvfb package)");
    else if (!chrome) config.virtual_display = std::string("no Chrome or Chromium that runs headed (the headless shell can't)");
    else config.virtual_display = std::pair{*xvfb, *chrome};
#else
    config.virtual_display = std::string(browser::VIRTUAL_DISPLAY_UNAVAILABLE);
#endif
    return config;
}

bool user_namespaces() {
    const auto flag = [](const char* path) -> std::optional<bool> {
        std::ifstream in(path);
        if (!in) return std::nullopt;
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return trim(text) == "1";
    };
    return !(flag("/proc/sys/kernel/apparmor_restrict_unprivileged_userns") == true || flag("/proc/sys/kernel/unprivileged_userns_clone") == false);
}

std::string normalize_url(std::string_view url) {
    url = trim(url);
    static constexpr std::string_view SCHEMES[] = {"about:", "data:", "file:", "chrome:"};
    if (url.empty() || url.find("://") != std::string_view::npos || std::ranges::any_of(SCHEMES, [&](auto s) { return url.starts_with(s); }))
        return std::string(url);
    return (url.starts_with("localhost") || url.starts_with("127.") ? "http://" : "https://") + std::string(url);
}

std::string_view Origin::server() const noexcept {
    switch (kind) {
    case Kind::Browser: return browser::SERVER_NAME;
    case Kind::Document: return docs::SERVER_NAME;
    case Kind::Vm: return vnc::SERVER_NAME;
    case Kind::Mcp: break;
    }
    return mcp_server;
}

// ---- the hub ------------------------------------------------------------------------------

SurfaceHub::SurfaceHub(HubConfig config)
    : config_(std::move(config)), vnc_passwords_(std::make_shared<Passwords>()), browser_(std::make_unique<BrowserProvider>(config_)), docs_(config_.fonts),
      vnc_({}, [p = vnc_passwords_](std::string_view endpoint) -> std::optional<std::string> {
          std::lock_guard lock(p->mutex);
          const auto it = p->by_endpoint.find(endpoint);
          return it == p->by_endpoint.end() ? std::nullopt : std::optional(it->second);
      }, config_.rfb),
      mcp_(std::make_unique<McpDeclared>())
#ifdef LOA_SURFACES_REMOTE_VIDEO
      , video_enabled_(config_.video), encoders_(config_.encoders)
#endif
{
}

SurfaceHub::~SurfaceHub() = default;

std::shared_ptr<SurfaceHub> SurfaceHub::make(HubConfig config) { return std::shared_ptr<SurfaceHub>(new SurfaceHub(std::move(config))); }

std::uint64_t SurfaceHub::subscribe(std::function<void(const HubEvent&)> sink) {
    std::lock_guard lock(mutex_);
    sinks_.emplace(++next_sink_, std::move(sink));
    return next_sink_;
}

void SurfaceHub::unsubscribe(std::uint64_t token) {
    std::lock_guard lock(mutex_);
    sinks_.erase(token);
}

void SurfaceHub::emit(const HubEvent& event) {
    std::vector<std::function<void(const HubEvent&)>> sinks;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [_, s] : sinks_) sinks.push_back(s);
    }
    for (const auto& s : sinks) s(event);
}

Opened SurfaceHub::remember(Opened opened) {
    {
        std::lock_guard lock(mutex_);
        if (const auto it = std::ranges::find(open_, opened.info.uri, [](const Opened& o) { return o.info.uri; }); it != open_.end()) return *it;
        open_.push_back(opened);
    }
    emit(hub_event::Opened{opened.info, opened.origin});
    return opened;
}

Awaitable<Result<Opened>> SurfaceHub::open(OpenRequest req) {
    const auto wrap = [](std::shared_ptr<cs::Surface> s, Origin origin) {
        auto info = s->info();
        return Opened{std::move(info), std::move(origin), std::move(s)};
    };
    Result<Opened> opened = fail(Errc::internal, "unhandled request");
    if (const auto* url = std::get_if<open_request::Url>(&req)) {
        auto server = co_await browser_->server();
        if (!server) co_return std::unexpected(server.error());
        auto tab = co_await (*server)->open_tab(normalize_url(url->url));
        if (!tab) co_return std::unexpected(tab.error());
        opened = wrap(std::move(*tab), {Origin::Kind::Browser});
    } else if (const auto* file = std::get_if<open_request::File>(&req)) {
        auto doc = co_await docs_.open_file(file->path);
        if (!doc) co_return std::unexpected(doc.error());
        opened = wrap(std::move(*doc), {Origin::Kind::Document});
    } else if (const auto* vm = std::get_if<open_request::Vm>(&req)) {
        const std::string address(trim(vm->address));
        const auto colon = address.rfind(':');
        std::uint16_t port = 0;
        const char* p = address.data() + colon + 1;
        if (colon == std::string::npos || colon == 0 || address.find('/') != std::string::npos ||
            std::from_chars(p + (*p == '+'), address.data() + address.size(), port).ptr != address.data() + address.size())
            co_return fail(Errc::invalid_argument, "not a host:port address: " + address);
        {
            std::lock_guard lock(vnc_passwords_->mutex);
            if (vm->password && !vm->password->empty()) vnc_passwords_->by_endpoint.insert_or_assign(address, *vm->password);
            else vnc_passwords_->by_endpoint.erase(address);
        }
        auto uri = vnc_.add_endpoint(vnc::Endpoint{address, address});
        if (!uri) co_return std::unexpected(uri.error().to_error());
        OpenRequest next = open_request::Uri{std::move(*uri)};
        co_return co_await open(std::move(next));
    } else {
        const auto& uri = std::get<open_request::Uri>(req).uri;
        if (auto found = this->opened(uri)) co_return std::move(*found);
        if (uri.server() == vnc::SERVER_NAME) {
            auto s = co_await vnc_.open_rfb(uri);
            if (!s) co_return std::unexpected(s.error().to_error());
            opened = wrap(std::move(*s), {Origin::Kind::Vm});
        } else {
            std::optional<cs::SurfaceInfo> info;
            std::optional<mcp::Manager> manager;
            {
                std::lock_guard lock(mcp_->mutex);
                if (const auto it = mcp_->declared.find(std::string(uri.server())); it != mcp_->declared.end())
                    for (const auto& i : it->second)
                        if (i.uri == uri) info = i;
                manager = mcp_->manager;
            }
            if (!info) co_return not_found(uri);
            if (!manager) co_return fail(Errc::unsupported, "no MCP manager");
            const auto server = std::string(uri.server());
            opened = wrap(std::make_shared<McpSurface>(std::move(*manager), server, std::move(*info), co_await asio::this_coro::executor),
                          {Origin::Kind::Mcp, server});
        }
    }
    co_return remember(std::move(*opened));
}

std::optional<Opened> SurfaceHub::opened(const cs::SurfaceUri& uri) const {
    std::lock_guard lock(mutex_);
    const auto it = std::ranges::find(open_, uri, [](const Opened& o) { return o.info.uri; });
    return it == open_.end() ? std::nullopt : std::optional(*it);
}

Awaitable<Result<void>> SurfaceHub::close(cs::SurfaceUri uri) {
    std::optional<Opened> closed;
    {
        std::lock_guard lock(mutex_);
        if (const auto it = std::ranges::find(open_, uri, [](const Opened& o) { return o.info.uri; }); it != open_.end()) {
            closed = std::move(*it);
            open_.erase(it);
        }
#ifdef LOA_SURFACES_REMOTE_VIDEO
        std::erase_if(videos_, [&](const auto& v) { return v.first == uri; });
#endif
    }
    if (!closed) co_return not_found(uri);
    if (closed->origin.kind == Origin::Kind::Browser)
        if (auto server = browser_->current())
            if (auto r = co_await server->close_tab(uri); !r) co_return r;
    if (closed->origin.kind == Origin::Kind::Document) docs_.close(uri);
    emit(hub_event::Closed{std::move(uri)});
    co_return Result<void>{};
}

Awaitable<std::vector<Listed>> SurfaceHub::list() {
    std::vector<Listed> out;
    std::vector<Opened> open;
    {
        std::lock_guard lock(mutex_);
        open = open_;
    }
    for (const auto& o : open) out.push_back({o.surface->info(), o.origin, true});
    std::vector<Listed> closed;
    {
        std::lock_guard lock(mcp_->mutex);
        for (const auto& [server, infos] : mcp_->declared)
            for (const auto& info : infos) closed.push_back({info, {Origin::Kind::Mcp, server}, false});
    }
    if (auto vms = co_await vnc_.list())
        for (auto& info : *vms) closed.push_back({std::move(info), {Origin::Kind::Vm}, false});
    for (auto& l : closed)
        if (!std::ranges::any_of(open, [&](const Opened& o) { return o.info.uri == l.info.uri; })) out.push_back(std::move(l));
    co_return out;
}

CaptureMode SurfaceHub::capture() const { return browser_->capture(); }
Result<void> SurfaceHub::set_capture(CaptureMode mode) { return browser_->set_capture(mode); }
bool SurfaceHub::capture_pending() const { return browser_->pending(); }

Result<std::shared_ptr<browser::Tab>> SurfaceHub::tab(const cs::SurfaceUri& uri) const {
    if (auto server = browser_->current())
        if (auto t = server->tab(uri)) return t;
    return not_found(uri);
}

Result<std::shared_ptr<docs::DocSurface>> SurfaceHub::document(const cs::SurfaceUri& uri) const { return docs_.surface(uri); }

Awaitable<std::vector<std::pair<std::string, std::string>>> SurfaceHub::refresh_declared(mcp::Manager manager) {
    {
        std::lock_guard lock(mcp_->mutex);
        mcp_->manager = manager;
    }
    using Declared = std::map<std::string, std::vector<cs::SurfaceInfo>>;
    using Failed = std::vector<std::pair<std::string, std::string>>;
    auto [declared, failed] = co_await runtime::offload([manager = std::move(manager)] {
        Declared declared;
        Failed failed;
        for (auto& view : manager.view(mcp::AllowAll{})) {
            if (view.status.kind != mcp::Status::Kind::Running) continue;
            auto surfaces = manager.surfaces(view.spec.name);
            if (!surfaces) {
                failed.emplace_back(view.spec.name, surfaces.error().to_string());
                continue;
            }
            std::vector<cs::SurfaceInfo> infos;
            for (auto& [uri, resource] : *surfaces) infos.push_back(declared_info(std::move(uri), resource));
            if (!infos.empty()) declared.emplace(view.spec.name, std::move(infos));
        }
        return std::pair{std::move(declared), std::move(failed)};
    });
    {
        std::lock_guard lock(mcp_->mutex);
        mcp_->declared = std::move(declared);
    }
    emit(hub_event::Declared{});
    co_return failed;
}

#ifdef LOA_SURFACES_REMOTE_VIDEO
Awaitable<std::shared_ptr<const video::LiveVideo>> SurfaceHub::encoders() {
    {
        std::lock_guard lock(mutex_);
        if (encoders_) co_return encoders_;
    }
    auto probed = co_await runtime::offload([ffmpeg = config_.ffmpeg] { return std::make_shared<const video::LiveVideo>(video::LiveVideo::probe(ffmpeg)); });
    std::lock_guard lock(mutex_);
    if (!encoders_) encoders_ = std::move(probed);
    co_return encoders_;
}

Awaitable<void> SurfaceHub::set_video(bool enabled) {
    video_enabled_ = enabled;
    std::vector<std::shared_ptr<video::VideoSurface>> videos;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [_, v] : videos_) videos.push_back(v);
    }
    for (const auto& v : videos)
        if (auto r = co_await v->set_video(enabled); !r) log::warn(LOG, "switching a surface's video: " + r.error().message());
}

Awaitable<Result<std::shared_ptr<cs::Surface>>> SurfaceHub::network_surface(cs::SurfaceUri uri) {
    auto found = opened(uri);
    if (!found) co_return not_found(uri);
    const bool live = (found->origin.kind == Origin::Kind::Browser || found->origin.kind == Origin::Kind::Vm) && found->info.mode == cs::SurfaceMode::Pixel;
    if (!live) co_return std::move(found->surface);
    const auto coded = [&]() -> std::shared_ptr<cs::Surface> { // under `mutex_`
        const auto it = std::ranges::find(videos_, uri, &decltype(videos_)::value_type::first);
        return it == videos_.end() ? nullptr : it->second;
    };
    {
        std::lock_guard lock(mutex_);
        if (auto v = coded()) co_return v;
    }
    auto live_video = co_await encoders();
    const auto ex = co_await asio::this_coro::executor;
    std::lock_guard lock(mutex_);
    if (auto v = coded()) co_return v;
    auto v = video::VideoSurface::make(std::move(found->surface), std::move(live_video), video_enabled_, ex);
    if (!v) co_return std::unexpected(v.error().to_error());
    videos_.emplace_back(uri, *v);
    co_return std::shared_ptr<cs::Surface>(std::move(*v));
}
#endif

Awaitable<void> SurfaceHub::shutdown() {
    {
        std::lock_guard lock(mutex_);
        open_.clear();
#ifdef LOA_SURFACES_REMOTE_VIDEO
        videos_.clear();
#endif
    }
    co_await browser_->shutdown();
}

core::Draft dom_opened(core::NodeId parent, const cs::SurfaceInfo& info, const Origin& origin) {
    core::Attrs attrs{
        {std::string(core::attr::URI), core::Value(info.uri.as_str())},
        {std::string(core::attr::MODE), core::Value(core::as_str(info.mode))},
        {std::string(core::attr::NAME), core::Value(info.name)},
        {std::string(core::attr::SERVER), core::Value(origin.server())},
        {std::string(core::attr::STATUS), core::Value(core::as_str(core::SurfaceStatus::Open))},
    };
    if (info.width > 0 && info.height > 0) {
        attrs.insert_or_assign(std::string(core::attr::WIDTH), core::Value(std::int64_t(info.width)));
        attrs.insert_or_assign(std::string(core::attr::HEIGHT), core::Value(std::int64_t(info.height)));
    }
    return core::Draft::insert(parent, core::ElementKind::Surface, std::move(attrs));
}

core::Draft dom_closed(core::NodeId node) {
    return core::Draft::set(node, std::string(core::attr::STATUS), core::Value(core::as_str(core::SurfaceStatus::Closed)));
}

} // namespace loa::surfaces
