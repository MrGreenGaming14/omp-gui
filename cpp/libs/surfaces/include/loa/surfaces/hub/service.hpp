#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/surfaces/browser/chrome.hpp"
#include "loa/surfaces/docs/raster.hpp"
#include "loa/surfaces/feed.hpp"
#include "loa/surfaces/hub/error.hpp"
#include "loa/surfaces/vnc/vnc.hpp"
#ifdef LOA_SURFACES_REMOTE_VIDEO
#include "loa/surfaces/hub/video.hpp"
#endif

namespace loa::mcp {
class Manager;
}
namespace loa::surfaces::browser {
class Tab;
}
namespace loa::surfaces::docs {
class DocSurface;
class DocsServer;
}

namespace loa::surfaces::hub {

using loa::contracts::Awaitable;
using Path = std::filesystem::path;
using loa::surfaces::CaptureMode;

struct VirtualDisplaySetup {
    Path xvfb;
    Path chrome;

    [[nodiscard]] static std::expected<VirtualDisplaySetup, std::string> find(std::optional<std::string_view> path_var,
                                                                              const std::optional<Path>& home);
    friend bool operator==(const VirtualDisplaySetup&, const VirtualDisplaySetup&) = default;
};

struct HubConfig {
    std::optional<browser::BrowserConfig> browser;
    docs::Fonts fonts;
    Path screenshot_dir;
    vnc::RfbOptions rfb;
#ifdef LOA_SURFACES_REMOTE_VIDEO
    VideoConfig video;
#endif
    CaptureMode capture = CaptureMode::Screencast;
    std::expected<VirtualDisplaySetup, std::string> virtual_display = std::unexpected(std::string());

    [[nodiscard]] static HubConfig discover(const Path& state_dir);
};

[[nodiscard]] bool user_namespaces();

class Origin {
  public:
    enum class Kind : std::uint8_t { Browser, Document, Vm, Mcp };

    [[nodiscard]] static Origin browser() { return Origin(Kind::Browser, {}); }
    [[nodiscard]] static Origin document() { return Origin(Kind::Document, {}); }
    [[nodiscard]] static Origin vm() { return Origin(Kind::Vm, {}); }
    [[nodiscard]] static Origin mcp(std::string server) { return Origin(Kind::Mcp, std::move(server)); }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::string_view server() const noexcept;

    friend bool operator==(const Origin&, const Origin&) = default;

  private:
    Origin(Kind kind, std::string server) : kind_(kind), server_(std::move(server)) {}
    Kind kind_;
    std::string server_;
};

struct Opened {
    cs::SurfaceInfo info;
    Origin origin;
    std::shared_ptr<cs::Surface> surface;

    [[nodiscard]] static Opened make(std::shared_ptr<cs::Surface> surface, Origin origin);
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
struct Declared {
    friend bool operator==(const Declared&, const Declared&) = default;
};
} // namespace hub_event
using HubEvent = std::variant<hub_event::Opened, hub_event::Closed, hub_event::Declared>;

class HubEventReceiver {
  public:
    struct State;
    explicit HubEventReceiver(std::shared_ptr<State> state) : state_(std::move(state)) {}

    [[nodiscard]] Awaitable<HubEvent> recv();
    [[nodiscard]] std::optional<HubEvent> try_recv();

  private:
    std::shared_ptr<State> state_;
};

namespace open_request {
struct Url {
    std::string url;
    friend bool operator==(const Url&, const Url&) = default;
};
struct File {
    Path path;
    friend bool operator==(const File&, const File&) = default;
};
struct Vm {
    std::string address;
    std::optional<std::string> password;
    friend bool operator==(const Vm&, const Vm&) = default;
};
struct Uri {
    cs::SurfaceUri uri;
    friend bool operator==(const Uri&, const Uri&) = default;
};
} // namespace open_request
using OpenRequest = std::variant<open_request::Url, open_request::File, open_request::Vm, open_request::Uri>;

[[nodiscard]] std::string debug(const OpenRequest& req);

class BrowserProvider;
class VncProvider;
class McpDeclared;

class SurfaceHub {
  public:
    [[nodiscard]] static std::shared_ptr<SurfaceHub> make(HubConfig config);
    ~SurfaceHub();
    SurfaceHub(const SurfaceHub&) = delete;
    SurfaceHub& operator=(const SurfaceHub&) = delete;

    [[nodiscard]] const HubConfig& config() const noexcept { return config_; }
    [[nodiscard]] std::optional<Path> browser_executable() const;
    [[nodiscard]] bool browser_sandboxed() const;

    [[nodiscard]] HubEventReceiver events();

    [[nodiscard]] Awaitable<Result<Opened>> open_request(OpenRequest req);
    [[nodiscard]] Awaitable<Result<Opened>> open_browser(std::string url);
    [[nodiscard]] Awaitable<Result<Opened>> open_document(Path path);
    [[nodiscard]] Awaitable<Result<Opened>> open_vm(std::string address, std::optional<std::string> password);
    [[nodiscard]] Awaitable<Result<Opened>> open(cs::SurfaceUri uri);

#ifdef LOA_SURFACES_REMOTE_VIDEO
    [[nodiscard]] RemoteVideo& video() noexcept { return *video_; }
    [[nodiscard]] Awaitable<Result<std::shared_ptr<cs::Surface>>> network_surface(cs::SurfaceUri uri);
#endif

    [[nodiscard]] CaptureMode capture() const;
    [[nodiscard]] Result<void> set_capture(CaptureMode mode);
    [[nodiscard]] bool capture_pending() const;

    [[nodiscard]] Awaitable<Result<std::shared_ptr<browser::Tab>>> tab(cs::SurfaceUri uri);
    [[nodiscard]] Result<std::shared_ptr<docs::DocSurface>> document(const cs::SurfaceUri& uri) const;

    [[nodiscard]] std::optional<Opened> opened(const cs::SurfaceUri& uri) const;
    [[nodiscard]] std::vector<Opened> open_surfaces() const;
    [[nodiscard]] Awaitable<Result<void>> close(cs::SurfaceUri uri);
    [[nodiscard]] Awaitable<std::vector<Listed>> list();

    [[nodiscard]] std::map<std::string, std::vector<cs::SurfaceInfo>> declared() const;
    [[nodiscard]] Awaitable<std::vector<std::pair<std::string, std::string>>> refresh_declared(mcp::Manager manager);

    [[nodiscard]] Awaitable<void> shutdown();

    [[nodiscard]] std::uint64_t next_tool_input_seq() noexcept { return tool_input_seq_.fetch_add(1) + 1; }
    [[nodiscard]] std::uint64_t tool_input_seq() const noexcept { return tool_input_seq_.load(); }

  private:
    explicit SurfaceHub(HubConfig config);
    void emit(const HubEvent& event);
    Opened register_opened(Opened opened);
    [[nodiscard]] Awaitable<std::vector<Listed>> listed();

    HubConfig config_;
    std::atomic<std::uint64_t> tool_input_seq_{0};
    std::shared_ptr<BrowserProvider> browser_;
    std::shared_ptr<docs::DocsServer> docs_;
    std::shared_ptr<VncProvider> vnc_;
    std::shared_ptr<McpDeclared> mcp_;
    mutable std::mutex mutex_;
    std::vector<Opened> open_;
    std::vector<std::weak_ptr<HubEventReceiver::State>> subscribers_;
#ifdef LOA_SURFACES_REMOTE_VIDEO
    std::unique_ptr<RemoteVideo> video_;
#endif
};

[[nodiscard]] std::string normalize_url(std::string_view url);

} // namespace loa::surfaces::hub
