#pragma once

// `SurfaceHub`: the app's surfaces in one place. It opens browser tabs (URL), documents (file),
// VM screens (address) and surfaces declared by MCP servers (`surface://` resources), keeps the open
// set, serves the agent's surface tools (locally and as loopback MCP servers) and, with
// LOA_SURFACES_REMOTE_VIDEO, recodes live surfaces as video for network viewers.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/core/patch.hpp"
#include "loa/runtime/error.hpp"
#include "loa/surfaces/browser.hpp"
#include "loa/surfaces/docs.hpp"
#include "loa/surfaces/vnc.hpp"
#ifdef LOA_SURFACES_REMOTE_VIDEO
#include "loa/surfaces/video.hpp"
#endif

namespace loa::mcp {
class Manager;
}

namespace loa::surfaces {

namespace cs = loa::contracts::surface;
using contracts::Awaitable;
using Path = std::filesystem::path;

struct HubConfig {
    std::optional<browser::BrowserConfig> browser;
    docs::Fonts fonts;
    Path screenshot_dir;
    vnc::Options rfb;
    CaptureMode capture = CaptureMode::Screencast;
    // Xvfb and a headed Chrome, or why the virtual display capture is unavailable.
    std::variant<std::string, std::pair<Path, Path>> virtual_display = std::string();
#ifdef LOA_SURFACES_REMOTE_VIDEO
    bool video = true;
    std::optional<video::FfmpegConfig> ffmpeg;
    std::shared_ptr<const video::LiveVideo> encoders; // probed lazily when none
#endif
    [[nodiscard]] static HubConfig discover(const Path& state_dir);
};

// Whether unprivileged user namespaces (Chrome's sandbox) are allowed.
[[nodiscard]] bool user_namespaces();
// `example.com` -> `https://example.com`, `localhost:3000` -> `http://...`; schemes kept.
[[nodiscard]] std::string normalize_url(std::string_view url);

struct Origin {
    enum class Kind : std::uint8_t { Browser, Document, Vm, Mcp } kind = Kind::Browser;
    std::string mcp_server; // for `Mcp`
    [[nodiscard]] std::string_view server() const noexcept;
    friend bool operator==(const Origin&, const Origin&) = default;
};

struct Opened {
    cs::SurfaceInfo info;
    Origin origin;
    std::shared_ptr<cs::Surface> surface;
};

struct Listed {
    cs::SurfaceInfo info;
    Origin origin;
    bool open = false;
    friend bool operator==(const Listed&, const Listed&) = default;
};

namespace hub_event {
struct Opened {
    cs::SurfaceInfo info;
    Origin origin;
    friend bool operator==(const Opened&, const Opened&) = default;
};
struct Closed {
    cs::SurfaceUri uri;
    friend bool operator==(const Closed&, const Closed&) = default;
};
struct Declared { // the MCP-declared surfaces changed
    friend bool operator==(const Declared&, const Declared&) = default;
};
} // namespace hub_event
using HubEvent = std::variant<hub_event::Opened, hub_event::Closed, hub_event::Declared>;

namespace open_request {
struct Url {
    std::string url;
};
struct File {
    Path path;
};
struct Vm {
    std::string address; // host:port
    std::optional<std::string> password;
};
struct Uri {
    cs::SurfaceUri uri;
};
} // namespace open_request
using OpenRequest = std::variant<open_request::Url, open_request::File, open_request::Vm, open_request::Uri>;

class BrowserProvider;
class McpDeclared;

class SurfaceHub : public std::enable_shared_from_this<SurfaceHub> {
  public:
    [[nodiscard]] static std::shared_ptr<SurfaceHub> make(HubConfig config);
    ~SurfaceHub();

    [[nodiscard]] const HubConfig& config() const noexcept { return config_; }

    // `sink` runs on the thread that caused the event. Returns a token for `unsubscribe`.
    std::uint64_t subscribe(std::function<void(const HubEvent&)> sink);
    void unsubscribe(std::uint64_t token);

    // Opens (or returns the already open) surface. Errors: `not_found`, `invalid_argument`
    // (address), `unsupported` (no browser / virtual display), `io`.
    [[nodiscard]] Awaitable<Result<Opened>> open(OpenRequest req);
    [[nodiscard]] Awaitable<Result<void>> close(cs::SurfaceUri uri);
    [[nodiscard]] std::optional<Opened> opened(const cs::SurfaceUri& uri) const;
    // Open surfaces first, then VM endpoints and MCP-declared surfaces not open.
    [[nodiscard]] Awaitable<std::vector<Listed>> list();

    [[nodiscard]] CaptureMode capture() const;
    [[nodiscard]] Result<void> set_capture(CaptureMode mode);
    // The browser runs another capture than chosen and has tabs, so the switch waits.
    [[nodiscard]] bool capture_pending() const;

    [[nodiscard]] Result<std::shared_ptr<browser::Tab>> tab(const cs::SurfaceUri& uri) const;
    [[nodiscard]] Result<std::shared_ptr<docs::DocSurface>> document(const cs::SurfaceUri& uri) const;

    // Re-reads the surfaces running MCP servers declare; returns `(server, error)` for failures.
    [[nodiscard]] Awaitable<std::vector<std::pair<std::string, std::string>>> refresh_declared(mcp::Manager manager);

#ifdef LOA_SURFACES_REMOTE_VIDEO
    [[nodiscard]] Awaitable<std::shared_ptr<const video::LiveVideo>> encoders();
    [[nodiscard]] bool video_enabled() const noexcept { return video_enabled_; }
    [[nodiscard]] Awaitable<void> set_video(bool enabled);
    // The surface network viewers get: a video recoding of live (browser, VM) pixel surfaces.
    [[nodiscard]] Awaitable<Result<std::shared_ptr<cs::Surface>>> network_surface(cs::SurfaceUri uri);
#endif

    [[nodiscard]] Awaitable<void> shutdown();
    // Input sequence numbers of tool-driven input.
    [[nodiscard]] std::uint64_t next_tool_input_seq() noexcept { return ++tool_input_seq_; }

  private:
    explicit SurfaceHub(HubConfig config);
    void emit(const HubEvent& event);
    Opened remember(Opened opened);
    [[nodiscard]] Awaitable<std::vector<Listed>> closed_listed();

    HubConfig config_;
    std::atomic<std::uint64_t> tool_input_seq_{0};
    struct Passwords;
    std::shared_ptr<Passwords> vnc_passwords_; // before `vnc_`, which reads them
    std::unique_ptr<BrowserProvider> browser_;
    docs::DocsServer docs_;
    vnc::RfbServer vnc_;
    std::unique_ptr<McpDeclared> mcp_;
    mutable std::mutex mutex_;
    std::vector<Opened> open_;
    std::map<std::uint64_t, std::function<void(const HubEvent&)>> sinks_;
    std::uint64_t next_sink_ = 0;
#ifdef LOA_SURFACES_REMOTE_VIDEO
    std::atomic<bool> video_enabled_;
    std::shared_ptr<const video::LiveVideo> encoders_;
    std::vector<std::pair<cs::SurfaceUri, std::shared_ptr<video::VideoSurface>>> videos_;
#endif
};

// Session DOM drafts recording a surface opened / closed under `parent`.
[[nodiscard]] core::Draft dom_opened(core::NodeId parent, const cs::SurfaceInfo& info, const Origin& origin);
[[nodiscard]] core::Draft dom_closed(core::NodeId node);

// ---- agent tools ----------------------------------------------------------------------------

inline constexpr std::string_view LIST = "surface_list", SCREENSHOT = "surface_screenshot", CLICK = "surface_click", TYPE = "surface_type",
                                  SCROLL = "surface_scroll", OPEN_BROWSER = "surface_open_browser", NAVIGATE = "surface_navigate",
                                  PAGE_TEXT = "surface_page_text", ELEMENTS = "surface_elements", DOCUMENT_DATA = "surface_document_data";

// The surface tools; `scope` (a server name) limits them to that server's surfaces.
[[nodiscard]] contracts::ToolSet tool_set(const std::shared_ptr<SurfaceHub>& hub, std::optional<std::string_view> scope);

// The surface tools as host tools; screenshots reach text-only callers as saved PNG files.
class SurfaceTools final : public contracts::HostTools, public std::enable_shared_from_this<SurfaceTools> {
  public:
    explicit SurfaceTools(std::shared_ptr<SurfaceHub> hub) : hub_(std::move(hub)), set_(tool_set(hub_, std::nullopt)) {}
    [[nodiscard]] const std::shared_ptr<SurfaceHub>& hub() const noexcept { return hub_; }
    [[nodiscard]] std::vector<contracts::HostToolSpec> specs() const { return set_.specs(); }
    [[nodiscard]] Awaitable<contracts::ToolOutput> run(std::string name, contracts::Json args, std::optional<std::string> scope) const;
    [[nodiscard]] Awaitable<std::expected<std::string, std::string>> call(std::string session_id, std::string tool, std::string args) const override;
    [[nodiscard]] Awaitable<std::expected<std::vector<contracts::OutputBlock>, std::string>> call_content(std::string session_id, std::string tool,
                                                                                                        std::string args) const override;

  private:
    std::shared_ptr<SurfaceHub> hub_;
    contracts::ToolSet set_;
    mutable std::atomic<std::uint64_t> shots_{0};
};

// MCP server names are `surface-<server>`, e.g. `surface-browser`.
inline constexpr std::string_view SERVER_PREFIX = "surface-";

// The built-in servers as streamable HTTP MCP servers at `http://127.0.0.1:<port>/<server>`, for
// harnesses that connect to MCP servers themselves. Each declares its surfaces as resources and
// requires the bearer token. Destroying it stops the server.
class McpEndpoint {
  public:
    // Tool calls run on the calling coroutine's executor, which needs threads besides the server's.
    [[nodiscard]] static Awaitable<Result<std::shared_ptr<McpEndpoint>>> start(std::shared_ptr<SurfaceHub> hub);
    ~McpEndpoint();
    [[nodiscard]] std::string url(std::string_view server) const;
    [[nodiscard]] const std::string& token() const noexcept { return token_; }
    [[nodiscard]] std::vector<contracts::McpServerSpec> specs() const;
    struct Server;

  private:
    McpEndpoint() = default;
    std::string base_, token_;
    std::unique_ptr<Server> server_;
};

} // namespace loa::surfaces
