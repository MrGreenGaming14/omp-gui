#include "loa/surfaces/hub/service.hpp"

#include <asio.hpp>
#include <asio/experimental/channel.hpp>

#include <algorithm>
#include <charconv>
#include <system_error>
#include <cstdlib>
#include <deque>
#include <fstream>

#include "loa/mcp/manager.hpp"
#include "loa/mcp/tool_filter.hpp"
#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/log.hpp"
#include "loa/surfaces/browser/server.hpp"
#include "loa/surfaces/docs/server.hpp"
#include "loa/surfaces/hub/mcp.hpp"
#include "loa/surfaces/hub/mcp_surface.hpp"
#include "loa/surfaces/vnc/surface.hpp"

namespace loa::surfaces::hub {

namespace {

constexpr std::size_t EVENT_CAPACITY = 64;
constexpr std::string_view LOG = "loa_surfaces::hub";

// `s` as Rust's `Debug` for `str` writes it.
std::string debug_str(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\0': out += "\\0"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
                    static constexpr char hex[] = "0123456789abcdef";
                    out += "\\u{";
                    if (static_cast<unsigned char>(c) >= 0x10) out += hex[static_cast<unsigned char>(c) >> 4];
                    out += hex[static_cast<unsigned char>(c) & 0xf];
                    out += '}';
                } else {
                    out += c;
                }
        }
    }
    return out + "\"";
}

std::string_view trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string_view::npos) return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n\f\v") - first + 1);
}

std::optional<bool> proc_flag(const char* path) {
    std::ifstream in(path);
    if (!in) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return trim(text) == "1";
}

// Rust `str::parse::<u16>`: an optional `+`, then decimal digits that fit.
bool is_port(std::string_view s) {
    if (s.starts_with('+')) s.remove_prefix(1);
    if (s.empty() || !std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; })) return false;
    std::uint16_t value = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    return ec == std::errc{} && end == s.data() + s.size();
}

CaptureMode mode_of(const browser::BrowserServer& server) {
    return std::holds_alternative<browser::Screencast>(server.config().capture) ? CaptureMode::Screencast : CaptureMode::VirtualDisplay;
}

// What a declared resource says about itself; without the `omp/surface` metadata it is a
// pixel surface (a document when it has a MIME type) of unknown size.
cs::SurfaceInfo declared_info(cs::SurfaceUri uri, const mcp::model::Resource& resource) {
    if (auto parsed = parse_resource(resource.raw); parsed && *parsed) return std::move(**parsed);
    const auto* title = resource.raw.find("title");
    std::string name = title && title->as_string() ? *title->as_string() : resource.name;
    const auto mode = resource.mime_type ? cs::SurfaceMode::Document : cs::SurfaceMode::Pixel;
    return cs::SurfaceInfo{std::move(uri), std::move(name), 0, 0, mode, resource.mime_type};
}

} // namespace

std::expected<VirtualDisplaySetup, std::string> VirtualDisplaySetup::find(std::optional<std::string_view> path_var,
                                                                          const std::optional<Path>& home) {
#if !defined(__linux__)
    (void)path_var;
    (void)home;
    return std::unexpected(std::string(browser::VIRTUAL_DISPLAY_UNAVAILABLE));
#else
    auto xvfb = browser::find_xvfb(path_var);
    if (!xvfb) return std::unexpected(std::string("Xvfb isn't installed (install the xvfb package)"));
    auto chrome = browser::find_chrome(path_var, home, true);
    if (!chrome) return std::unexpected(std::string("no Chrome or Chromium that runs headed (the headless shell can't)"));
    return VirtualDisplaySetup{std::move(*xvfb), std::move(*chrome)};
#endif
}

HubConfig HubConfig::discover(const Path& state_dir) {
    HubConfig config;
    if (auto browser = browser::BrowserConfig::discover()) {
        browser->profile_root = state_dir / "browser";
        browser->sandbox = user_namespaces();
        config.browser = std::move(*browser);
    }
    const char* path = std::getenv("PATH");
    const auto path_var = path ? std::optional<std::string_view>(path) : std::nullopt;
    config.fonts = docs::Fonts::system();
    config.screenshot_dir = state_dir / "screenshots";
#ifdef LOA_SURFACES_REMOTE_VIDEO
    config.video = VideoConfig::discover();
#endif
    config.capture = CaptureMode::Screencast;
    config.virtual_display = VirtualDisplaySetup::find(path_var, loa::runtime::fs::home());
    return config;
}

bool user_namespaces() {
    const bool restricted = proc_flag("/proc/sys/kernel/apparmor_restrict_unprivileged_userns") == std::optional(true);
    const bool disabled = proc_flag("/proc/sys/kernel/unprivileged_userns_clone") == std::optional(false);
    return !(restricted || disabled);
}

std::string_view Origin::server() const noexcept {
    switch (kind_) {
        case Kind::Browser: return browser::SERVER_NAME;
        case Kind::Document: return docs::SERVER_NAME;
        case Kind::Vm: return vnc::SERVER_NAME;
        case Kind::Mcp: break;
    }
    return server_;
}

Opened Opened::make(std::shared_ptr<cs::Surface> surface, Origin origin) {
    auto info = surface->info();
    return Opened{std::move(info), std::move(origin), std::move(surface)};
}

std::string debug(const OpenRequest& req) {
    return std::visit(
        [](const auto& r) -> std::string {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, open_request::Url>) {
                return "Url(" + debug_str(r.url) + ")";
            } else if constexpr (std::is_same_v<T, open_request::File>) {
                return "File(" + debug_str(r.path.string()) + ")";
            } else if constexpr (std::is_same_v<T, open_request::Vm>) {
                const std::string password = r.password ? "Some(" + debug_str(*r.password) + ")" : "None";
                return "Vm { address: " + debug_str(r.address) + ", password: " + password + " }";
            } else {
                return "Uri(SurfaceUri(" + debug_str(r.uri.as_str()) + "))";
            }
        },
        req);
}

struct HubEventReceiver::State {
    std::mutex mutex;
    std::deque<HubEvent> queue;
    // Created by the first `recv` on its executor; never replaced.
    std::unique_ptr<asio::experimental::channel<void(asio::error_code)>> signal;

    void push(const HubEvent& event) {
        std::lock_guard lock(mutex);
        if (queue.size() == EVENT_CAPACITY) queue.pop_front();
        queue.push_back(event);
        if (signal) {
            auto* channel = signal.get();
            asio::post(channel->get_executor(), [channel] { channel->try_send(asio::error_code{}); });
        }
    }
};

std::optional<HubEvent> HubEventReceiver::try_recv() {
    std::lock_guard lock(state_->mutex);
    if (state_->queue.empty()) return std::nullopt;
    HubEvent event = std::move(state_->queue.front());
    state_->queue.pop_front();
    return event;
}

Awaitable<HubEvent> HubEventReceiver::recv() {
    auto state = state_;
    const auto executor = co_await asio::this_coro::executor;
    for (;;) {
        asio::experimental::channel<void(asio::error_code)>* signal = nullptr;
        {
            std::lock_guard lock(state->mutex);
            if (!state->queue.empty()) {
                HubEvent event = std::move(state->queue.front());
                state->queue.pop_front();
                co_return event;
            }
            if (!state->signal) {
                state->signal = std::make_unique<asio::experimental::channel<void(asio::error_code)>>(executor, 1);
            }
            signal = state->signal.get();
        }
        co_await signal->async_receive(asio::as_tuple(asio::use_awaitable));
    }
}

// Browser tabs on the installed Chrome, launched on first use and relaunched to switch capture.
class BrowserProvider {
  public:
    BrowserProvider(std::optional<browser::BrowserConfig> config, std::expected<VirtualDisplaySetup, std::string> display,
                    CaptureMode capture)
        : config_(std::move(config)), virtual_display_(std::move(display)), capture_(capture) {}

    CaptureMode capture() const {
        std::lock_guard lock(mutex_);
        return capture_;
    }

    Result<void> set_capture(CaptureMode mode) {
        if (mode == CaptureMode::VirtualDisplay) {
            if (auto setup = display(); !setup) return std::unexpected(std::move(setup.error()));
        }
        std::lock_guard lock(mutex_);
        capture_ = mode;
        return {};
    }

    bool capture_pending() const {
        std::lock_guard lock(mutex_);
        return server_ && mode_of(*server_) != capture_ && !server_->tabs().empty();
    }

    std::shared_ptr<browser::BrowserServer> current() const {
        std::lock_guard lock(mutex_);
        return server_;
    }

    Result<std::shared_ptr<browser::Tab>> tab(const cs::SurfaceUri& uri) const {
        if (auto server = current()) {
            if (auto tab = server->tab(uri)) return std::move(*tab);
        }
        return std::unexpected(HubError::not_found(uri));
    }

    Awaitable<Result<Opened>> open(const std::string& url) {
        auto server = co_await this->server();
        if (!server) co_return std::unexpected(std::move(server.error()));
        auto tab = co_await (*server)->open_tab(normalize_url(url));
        if (!tab) co_return std::unexpected(HubError::other(tab.error().message()));
        co_return Opened::make(std::move(*tab), Origin::browser());
    }

    Awaitable<Result<void>> close(cs::SurfaceUri uri) {
        if (auto server = current()) {
            if (auto closed = co_await server->close_tab(std::move(uri)); !closed) {
                co_return std::unexpected(HubError::other(closed.error().message()));
            }
        }
        co_return Result<void>{};
    }

    Awaitable<void> shutdown() {
        std::shared_ptr<browser::BrowserServer> server;
        {
            std::lock_guard lock(mutex_);
            server = std::exchange(server_, nullptr);
        }
        if (server) {
            if (auto stopped = co_await server->shutdown(); !stopped) runtime::log::warn(LOG, "stopping the browser: " + stopped.error().message());
        }
    }

  private:
    Result<VirtualDisplaySetup> display() const {
        if (!virtual_display_) return std::unexpected(HubError::no_virtual_display(virtual_display_.error()));
        return *virtual_display_;
    }

    // The running browser, relaunched for another capture once its tabs are closed.
    Awaitable<Result<std::shared_ptr<browser::BrowserServer>>> server() {
        const CaptureMode mode = capture();
        if (auto running = current()) {
            if (mode_of(*running) == mode || !running->tabs().empty()) co_return running;
            if (auto stopped = co_await running->shutdown(); !stopped) {
                runtime::log::warn(LOG, "stopping the browser to switch its capture: " + stopped.error().message());
            }
            std::lock_guard lock(mutex_);
            if (server_ == running) server_.reset();
        }
        if (!config_) co_return std::unexpected(HubError::no_browser());
        auto config = *config_;
        if (mode == CaptureMode::VirtualDisplay) {
            auto setup = display();
            if (!setup) co_return std::unexpected(std::move(setup.error()));
            config.executable = setup->chrome;
            config.capture = browser::VirtualDisplayConfig::make(setup->xvfb);
        }
        if (config.profile_root) {
            std::error_code ec;
            std::filesystem::create_directories(*config.profile_root, ec);
            if (ec) co_return std::unexpected(HubError::other(browser::BrowserError::io(ec.message()).message()));
        }
        auto launched = co_await browser::BrowserServer::launch(std::move(config));
        if (!launched) co_return std::unexpected(HubError::other(launched.error().message()));
        std::lock_guard lock(mutex_);
        server_ = *launched;
        co_return std::move(*launched);
    }

    std::optional<browser::BrowserConfig> config_;
    std::expected<VirtualDisplaySetup, std::string> virtual_display_;
    mutable std::mutex mutex_;
    CaptureMode capture_;
    std::shared_ptr<browser::BrowserServer> server_;
};

// RFB endpoints by `host:port`; they stay listed after closing for reconnects.
class VncProvider {
  public:
    explicit VncProvider(vnc::RfbOptions options)
        : server_({},
                  vnc::password_fn([passwords = passwords_](std::string_view endpoint) -> std::optional<std::string> {
                      std::lock_guard lock(passwords->mutex);
                      const auto it = passwords->by_endpoint.find(std::string(endpoint));
                      if (it == passwords->by_endpoint.end()) return std::nullopt;
                      return it->second;
                  }),
                  options) {}

    Awaitable<std::vector<Listed>> list() {
        auto infos = co_await server_.list();
        std::vector<Listed> listed;
        if (infos) {
            for (auto& info : *infos) listed.push_back(Listed{std::move(info), Origin::vm(), false});
        }
        co_return listed;
    }

    Awaitable<Result<Opened>> open(const open_request::Vm& vm) {
        const std::string address(trim(vm.address));
        const auto colon = address.rfind(':');
        const std::string_view host = colon == std::string::npos ? std::string_view() : std::string_view(address).substr(0, colon);
        const std::string_view port = colon == std::string::npos ? std::string_view() : std::string_view(address).substr(colon + 1);
        if (host.empty() || host.find('/') != std::string_view::npos || !is_port(port)) {
            co_return std::unexpected(HubError::address(address));
        }
        {
            std::lock_guard lock(passwords_->mutex);
            if (vm.password && !vm.password->empty()) {
                passwords_->by_endpoint.insert_or_assign(address, *vm.password);
            } else {
                passwords_->by_endpoint.erase(address);
            }
        }
        auto added = server_.add_endpoint(vnc::RfbEndpoint{address, address});
        if (!added) co_return std::unexpected(HubError::surface(std::move(added.error())));
        co_return co_await open(std::move(*added));
    }

    Awaitable<Result<Opened>> open(cs::SurfaceUri uri) {
        auto surface = co_await server_.open_rfb(std::move(uri));
        if (!surface) co_return std::unexpected(HubError::surface(std::move(surface.error())));
        co_return Opened::make(std::move(*surface), Origin::vm());
    }

  private:
    // VNC passwords the user typed, kept in memory for reconnects.
    struct Passwords {
        std::mutex mutex;
        std::map<std::string, std::string> by_endpoint;
    };
    std::shared_ptr<Passwords> passwords_ = std::make_shared<Passwords>();
    vnc::RfbServer server_;
};

// Surfaces third party MCP servers declare, opened as `McpSurface`s.
class McpDeclared {
  public:
    std::map<std::string, std::vector<cs::SurfaceInfo>> declared() const {
        std::lock_guard lock(mutex_);
        return declared_;
    }

    // The MCP calls block, so they run on their own thread.
    Awaitable<std::vector<std::pair<std::string, std::string>>> refresh(mcp::Manager manager) {
        {
            std::lock_guard lock(mutex_);
            manager_ = manager;
        }
        using Declared = std::map<std::string, std::vector<cs::SurfaceInfo>>;
        using Failed = std::vector<std::pair<std::string, std::string>>;
        auto [declared, failed] = co_await loa::runtime::offload([manager = std::move(manager)] {
            Declared declared;
            Failed failed;
            for (auto& view : manager.view(mcp::AllowAll{})) {
                if (view.status.kind != mcp::Status::Kind::Running) continue;
                auto name = view.spec.name;
                auto surfaces = manager.surfaces(name);
                if (!surfaces) {
                    failed.emplace_back(std::move(name), surfaces.error().to_string());
                    continue;
                }
                std::vector<cs::SurfaceInfo> infos;
                for (auto& [uri, resource] : *surfaces) infos.push_back(declared_info(std::move(uri), resource));
                if (!infos.empty()) declared.emplace(std::move(name), std::move(infos));
            }
            return std::pair{std::move(declared), std::move(failed)};
        });
        std::lock_guard lock(mutex_);
        declared_ = std::move(declared);
        co_return failed;
    }

    std::vector<Listed> listed() const {
        std::lock_guard lock(mutex_);
        std::vector<Listed> all;
        for (const auto& [server, infos] : declared_) {
            for (const auto& info : infos) all.push_back(Listed{info, Origin::mcp(server), false});
        }
        return all;
    }

    Awaitable<Result<Opened>> open(const Listed& found) {
        const std::string server(found.origin.server());
        std::optional<mcp::Manager> manager;
        {
            std::lock_guard lock(mutex_);
            manager = manager_;
        }
        if (!manager) co_return std::unexpected(HubError::no_mcp());
        const auto executor = co_await asio::this_coro::executor;
        auto surface = std::make_shared<McpSurface>(std::move(*manager), server, found.info, executor);
        co_return Opened::make(std::move(surface), Origin::mcp(server));
    }

  private:
    mutable std::mutex mutex_;
    std::map<std::string, std::vector<cs::SurfaceInfo>> declared_;
    std::optional<mcp::Manager> manager_;
};

SurfaceHub::SurfaceHub(HubConfig config) : config_(std::move(config)) {
    browser_ = std::make_shared<BrowserProvider>(config_.browser, config_.virtual_display, config_.capture);
    docs_ = std::make_shared<docs::DocsServer>(config_.fonts);
    vnc_ = std::make_shared<VncProvider>(config_.rfb);
    mcp_ = std::make_shared<McpDeclared>();
#ifdef LOA_SURFACES_REMOTE_VIDEO
    video_ = std::make_unique<RemoteVideo>(config_.video);
#endif
}

SurfaceHub::~SurfaceHub() = default;

std::shared_ptr<SurfaceHub> SurfaceHub::make(HubConfig config) { return std::shared_ptr<SurfaceHub>(new SurfaceHub(std::move(config))); }

std::optional<Path> SurfaceHub::browser_executable() const {
    if (!config_.browser) return std::nullopt;
    return config_.browser->executable;
}

bool SurfaceHub::browser_sandboxed() const { return config_.browser && config_.browser->sandbox; }

HubEventReceiver SurfaceHub::events() {
    auto state = std::make_shared<HubEventReceiver::State>();
    std::lock_guard lock(mutex_);
    std::erase_if(subscribers_, [](const auto& weak) { return weak.expired(); });
    subscribers_.push_back(state);
    return HubEventReceiver(std::move(state));
}

void SurfaceHub::emit(const HubEvent& event) {
    std::vector<std::shared_ptr<HubEventReceiver::State>> live;
    {
        std::lock_guard lock(mutex_);
        for (const auto& weak : subscribers_) {
            if (auto state = weak.lock()) live.push_back(std::move(state));
        }
    }
    for (const auto& state : live) state->push(event);
}

Awaitable<Result<Opened>> SurfaceHub::open_request(OpenRequest req) {
    Result<Opened> opened = std::unexpected(HubError::no_mcp());
    if (const auto* url = std::get_if<open_request::Url>(&req)) {
        opened = co_await browser_->open(url->url);
    } else if (const auto* file = std::get_if<open_request::File>(&req)) {
        auto surface = co_await docs_->open_file(file->path);
        if (!surface) co_return std::unexpected(HubError::other(surface.error().message()));
        opened = Opened::make(std::move(*surface), Origin::document());
    } else if (const auto* vm = std::get_if<open_request::Vm>(&req)) {
        opened = co_await vnc_->open(*vm);
    } else {
        const auto& uri = std::get<open_request::Uri>(req).uri;
        if (auto found = this->opened(uri)) co_return std::move(*found);
        const auto listed = co_await this->listed();
        const auto it = std::ranges::find_if(listed, [&](const Listed& l) { return l.info.uri == uri; });
        if (it == listed.end()) co_return std::unexpected(HubError::not_found(uri));
        opened = it->origin.kind() == Origin::Kind::Vm ? co_await vnc_->open(uri) : co_await mcp_->open(*it);
    }
    if (!opened) co_return std::unexpected(std::move(opened.error()));
    co_return register_opened(std::move(*opened));
}

Awaitable<Result<Opened>> SurfaceHub::open_browser(std::string url) { return open_request(open_request::Url{std::move(url)}); }

Awaitable<Result<Opened>> SurfaceHub::open_document(Path path) { return open_request(open_request::File{std::move(path)}); }

Awaitable<Result<Opened>> SurfaceHub::open_vm(std::string address, std::optional<std::string> password) {
    return open_request(open_request::Vm{std::move(address), std::move(password)});
}

Awaitable<Result<Opened>> SurfaceHub::open(cs::SurfaceUri uri) { return open_request(open_request::Uri{std::move(uri)}); }

#ifdef LOA_SURFACES_REMOTE_VIDEO
Awaitable<Result<std::shared_ptr<cs::Surface>>> SurfaceHub::network_surface(cs::SurfaceUri uri) {
    auto found = opened(uri);
    if (!found) co_return std::unexpected(HubError::not_found(uri));
    co_return co_await video_->surface(std::move(*found));
}
#endif

CaptureMode SurfaceHub::capture() const { return browser_->capture(); }

Result<void> SurfaceHub::set_capture(CaptureMode mode) { return browser_->set_capture(mode); }

bool SurfaceHub::capture_pending() const { return browser_->capture_pending(); }

Awaitable<Result<std::shared_ptr<browser::Tab>>> SurfaceHub::tab(cs::SurfaceUri uri) { co_return browser_->tab(uri); }

Result<std::shared_ptr<docs::DocSurface>> SurfaceHub::document(const cs::SurfaceUri& uri) const {
    auto surface = docs_->surface(uri);
    if (!surface) return std::unexpected(HubError::not_found(uri));
    return std::move(*surface);
}

Opened SurfaceHub::register_opened(Opened opened) {
    {
        std::lock_guard lock(mutex_);
        const auto it = std::ranges::find_if(open_, [&](const Opened& o) { return o.info.uri == opened.info.uri; });
        if (it != open_.end()) return *it;
        open_.push_back(opened);
    }
    emit(hub_event::Opened{opened.info, opened.origin});
    return opened;
}

std::optional<Opened> SurfaceHub::opened(const cs::SurfaceUri& uri) const {
    std::lock_guard lock(mutex_);
    const auto it = std::ranges::find_if(open_, [&](const Opened& o) { return o.info.uri == uri; });
    if (it == open_.end()) return std::nullopt;
    return *it;
}

std::vector<Opened> SurfaceHub::open_surfaces() const {
    std::lock_guard lock(mutex_);
    return open_;
}

Awaitable<Result<void>> SurfaceHub::close(cs::SurfaceUri uri) {
    std::optional<Opened> closed;
    {
        std::lock_guard lock(mutex_);
        const auto it = std::ranges::find_if(open_, [&](const Opened& o) { return o.info.uri == uri; });
        if (it != open_.end()) {
            closed = std::move(*it);
            open_.erase(it);
        }
    }
    if (!closed) co_return std::unexpected(HubError::not_found(uri));
#ifdef LOA_SURFACES_REMOTE_VIDEO
    video_->forget(&uri);
#endif
    if (closed->origin.kind() == Origin::Kind::Browser) {
        if (auto done = co_await browser_->close(uri); !done) co_return std::unexpected(std::move(done.error()));
    } else if (closed->origin.kind() == Origin::Kind::Document) {
        docs_->close(uri);
    }
    emit(hub_event::Closed{std::move(uri)});
    co_return Result<void>{};
}

// Closed surfaces that open by uri: declared ones, then VM endpoints.
Awaitable<std::vector<Listed>> SurfaceHub::listed() {
    std::vector<Listed> listed = mcp_->listed();
    auto vms = co_await vnc_->list();
    std::ranges::move(vms, std::back_inserter(listed));
    co_return listed;
}

Awaitable<std::vector<Listed>> SurfaceHub::list() {
    const auto open = open_surfaces();
    std::vector<Listed> listed;
    listed.reserve(open.size());
    for (const auto& o : open) listed.push_back(Listed{o.surface->info(), o.origin, true});
    for (auto& l : co_await this->listed()) {
        const bool is_open = std::ranges::any_of(open, [&](const Opened& o) { return o.info.uri == l.info.uri; });
        if (!is_open) listed.push_back(std::move(l));
    }
    co_return listed;
}

std::map<std::string, std::vector<cs::SurfaceInfo>> SurfaceHub::declared() const { return mcp_->declared(); }

Awaitable<std::vector<std::pair<std::string, std::string>>> SurfaceHub::refresh_declared(mcp::Manager manager) {
    auto failed = co_await mcp_->refresh(std::move(manager));
    emit(hub_event::Declared{});
    co_return failed;
}

Awaitable<void> SurfaceHub::shutdown() {
    {
        std::lock_guard lock(mutex_);
        open_.clear();
    }
#ifdef LOA_SURFACES_REMOTE_VIDEO
    video_->forget(nullptr);
#endif
    co_await browser_->shutdown();
}

std::string normalize_url(std::string_view url) {
    const auto first = url.find_first_not_of(" \t\r\n\f\v");
    const auto last = url.find_last_not_of(" \t\r\n\f\v");
    url = first == std::string_view::npos ? std::string_view() : url.substr(first, last - first + 1);
    const bool has_scheme = url.find("://") != std::string_view::npos ||
                            std::ranges::any_of(std::array<std::string_view, 4>{"about:", "data:", "file:", "chrome:"},
                                                [&](std::string_view s) { return url.starts_with(s); });
    if (has_scheme || url.empty()) return std::string(url);
    if (url.starts_with("localhost") || url.starts_with("127.")) return "http://" + std::string(url);
    return "https://" + std::string(url);
}

} // namespace loa::surfaces::hub
