#pragma once

// The Surfaces panel tab: browser tabs, documents, VM screens and surfaces MCP servers declare,
// each in a tab drawn by `SurfaceView`, after a launcher that opens them. Owns the `SurfaceHub`,
// serves its `surface_*` tools to sessions (host tools, or the loopback MCP endpoint) and records
// opened surfaces in the shown session.

// First: `SurfaceHub` declares a member named `emit`, which Qt headers define away.
#include "loa/surfaces/hub.hpp"

#include <map>
#include <memory>
#include <optional>
#include <vector>

#include <QWidget>

#include "loa/bus/writer.hpp"

class QButtonGroup;
class QLabel;
class QLineEdit;
class QPushButton;
class QTabWidget;
class QVBoxLayout;

namespace loa::ui {

namespace cs = contracts::surface;
struct Workbench;
struct SessionEvent;
class SurfaceView;
class Toggler;

class Surfaces : public QWidget {
  public:
    explicit Surfaces(Workbench& wb);
    ~Surfaces() override;

    [[nodiscard]] const std::shared_ptr<surfaces::SurfaceHub>& hub() const { return hub_; }
    // Shows the launcher with `field` (url, path, address) focused.
    void launcher(const QString& field = {});

  private:
    QWidget* build_launcher();
    QWidget* browser_section();
    QWidget* video_section();
    QWidget* document_section();
    QWidget* vm_section();
    void start(const QString& what, surfaces::OpenRequest request);
    void show(const surfaces::Opened& opened);
    void close_tab(int index);
    void detach(const cs::SurfaceUri& uri);
    void hub_event(const surfaces::HubEvent& event);
    void list();
    void listed(std::vector<surfaces::Listed> listed);
    void refresh_declared();
    void set_capture(surfaces::CaptureMode mode);
    void render_capture(bool pending);
    void set_video(bool enabled);
    void render_video();
    void set_status(const QString& text, const char* tone);
    void record(const surfaces::Opened& opened);
    void record_closed(const cs::SurfaceUri& uri);
    void session_event(const SessionEvent& event);

    Workbench& wb_;
    std::shared_ptr<surfaces::SurfaceHub> hub_;
    std::shared_ptr<surfaces::SurfaceTools> tools_;
    std::shared_ptr<surfaces::McpEndpoint> endpoint_;
    std::uint64_t subscription_ = 0;
    QTabWidget* tabs_;
    std::map<cs::SurfaceUri, SurfaceView*> views_;
    // Launcher parts.
    QLabel* status_ = nullptr;
    QLineEdit* url_ = nullptr;
    QLineEdit* path_ = nullptr;
    QLineEdit* address_ = nullptr;
    QLineEdit* password_ = nullptr;
    QLabel* browser_note_ = nullptr;
    QLabel* capture_note_ = nullptr;
    QButtonGroup* capture_ = nullptr;
    Toggler* video_ = nullptr;
    QLabel* video_note_ = nullptr;
    QLabel* hardware_note_ = nullptr;
    QVBoxLayout* vms_ = nullptr;
    QVBoxLayout* declared_ = nullptr;
#ifdef LOA_SURFACES_REMOTE_VIDEO
    std::shared_ptr<const surfaces::video::LiveVideo> encoders_;
#endif
    // The `<surface>` elements recorded per surface: session and node.
    std::map<cs::SurfaceUri, std::vector<std::pair<bus::SessionId, core::NodeId>>> recorded_;
    // Surfaces opened while no session was shown; recorded in the next one shown.
    std::vector<cs::SurfaceUri> unrecorded_;
};

} // namespace loa::ui
