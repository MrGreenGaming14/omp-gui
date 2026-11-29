#pragma once

// What every GUI feature is built over: the concrete library objects (`Services`, made once at boot)
// and the feature widgets wired together (`Workbench`, non-owning).

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <QString>

#include "loa/mcp/manager.hpp"
#include "loa/models/service.hpp"
#include "loa/projects/projects.hpp"
#include "loa/runtime/error.hpp"
#include "loa/session/library.hpp"
#include "loa/settings/app/store.hpp"
#include "loa/trust/key.hpp"
#include "loa/trust/keystore.hpp"
#include "loa/trust/store.hpp"

namespace loa::ui {

// The access check every session writer asks about peer requests; refuses all until `set`.
class PeerAccess final : public bus::Authorize {
  public:
    PeerAccess();
    void set(std::shared_ptr<const bus::Authorize> authorize);
    [[nodiscard]] std::expected<void, bus::Denied> authorize(const bus::SessionId& session, const bus::NodeKey& requester,
                                                             const core::Draft& draft, const core::Dom& dom) const override;

  private:
    mutable std::mutex mutex_;
    std::shared_ptr<const bus::Authorize> inner_;
};

struct Services {
    // `loa` under the platform data dir; sessions, omp state and the config live under it.
    std::filesystem::path data, sessions, omp, home;
    // The folder the app was launched in (its first argument), else the temp folder.
    std::filesystem::path workspace;
    settings::app::ConfigStore config;
    // This node: identity, public key text and host name.
    trust::NodeIdentity identity;
    trust::KeySource key_source;
    std::string node_key, node_label;
    std::shared_ptr<PeerAccess> peer_access;
    std::shared_ptr<trust::GrantStore> grants;
    std::shared_ptr<mcp::Manager> mcp;
    std::shared_ptr<session::Library> library;
    // The model screens' backend over omp and the other harnesses' accounts.
    std::shared_ptr<models::Backend> models;
    // omp's one-shot small model for digests, compaction and the advisor; null without omp.
    std::shared_ptr<const projects::Summarizers> small;
    // Shown once the window is up: a temporary key, unreadable sessions.
    std::vector<std::string> warnings;

    // This machine's services under `data` (the platform data dir when empty).
    [[nodiscard]] static Result<std::unique_ptr<Services>> load(std::optional<std::string> folder,
                                                                std::filesystem::path data = {});
    // The central config; on failure a notice and the defaults.
    [[nodiscard]] settings::app::Config read_config() const;
    // Edits the central config; on failure a notice naming `what` and false.
    template <typename F>
    bool edit_config(const char* what, F&& change) const;
};

class SessionRuntime;
class CommandTable;
class MainWindow;
class Sessions;
class Composer;
class Transcript;
class Decisions;
class Panel;
class SettingsHost;
class Terminals;
class Surfaces;
class Projects;
class Peers;
class Tools;

// Passed to every feature's constructor; features fill their own slot when built.
struct Workbench {
    Services& services;
    SessionRuntime& runtime;
    CommandTable& commands;
    MainWindow* window = nullptr;
    Sessions* sessions = nullptr;
    Composer* composer = nullptr;
    Transcript* transcript = nullptr;
    Decisions* decisions = nullptr;
    Panel* panel = nullptr;
    SettingsHost* settings = nullptr;
    Terminals* terminals = nullptr;
    Surfaces* surfaces = nullptr;
    Projects* projects = nullptr;
    Peers* peers = nullptr;
    Tools* tools = nullptr;
};

// A one-line notice under the center content (the main window's), e.g. a failed save.
void notify(const QString& text);
// Shows a desktop notification (libnotify on Linux); the error says why it could not. Blocks briefly:
// call it off the GUI thread.
Result<> desktop_notify(const std::string& heading, const std::string& summary);
// `what: error` as a notice.
void report(QStringView what, const Error& error);

template <typename F>
bool Services::edit_config(const char* what, F&& change) const {
    auto result = config.edit([&](settings::app::Config& c) { change(c); });
    if (result) return true;
    notify(QStringLiteral("Can't save the %1: %2").arg(QLatin1String(what), QString::fromStdString(result.error().to_string())));
    return false;
}

} // namespace loa::ui
