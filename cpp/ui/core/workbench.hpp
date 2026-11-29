#pragma once

// What every GUI feature is built over: the concrete library objects (`Services`, made once at boot)
// and the feature widgets wired together (`Workbench`, non-owning).

#include <filesystem>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <QString>

#include "loa/harness/omp/oneshot.hpp"
#include "loa/mcp/mcp.hpp"
#include "loa/models/service.hpp"
#include "loa/projects/projects.hpp"
#include "loa/runtime/error.hpp"
#include "loa/session/library.hpp"
#include "loa/settings/settings.hpp"
#include "loa/trust/key.hpp"
#include "loa/trust/keystore.hpp"
#include "loa/trust/store.hpp"

// Declared, not included: `loa/p2p/node.hpp` has a member named `emit`, which Qt defines away.
namespace loa::p2p {
class Node;
} // namespace loa::p2p

namespace loa::ui {

// The access check every session writer asks about peer requests; refuses all until `set`.
class PeerAccess final : public bus::Authorize {
  public:
    PeerAccess();
    void set(std::shared_ptr<const bus::Authorize> authorize);
    [[nodiscard]] std::expected<void, bus::Denied> authorize(const bus::SessionId& session, const bus::NodeKey& requester,
                                                             const core::Draft& draft, const core::Dom& dom) const override;

  private:
    mutable std::shared_mutex mutex_;
    std::shared_ptr<const bus::Authorize> inner_;
};

// omp's one-shot small model (`omp -p`): `on(model)` is a summarizer on `model` (none: `@smol`) and
// the model name to record.
class SmallModel {
  public:
    explicit SmallModel(harness::omp::OneShot base) : base_(std::move(base)) {}
    [[nodiscard]] std::pair<std::shared_ptr<const contracts::Summarizer>, std::optional<std::string>> on(
        std::optional<std::string_view> model) const;

  private:
    harness::omp::OneShot base_;
};

struct Services {
    // `loa` under the platform data dir; sessions, omp state and the config live under it.
    std::filesystem::path data, sessions, omp, home;
    // The folder the app was launched in (its first argument), else the temp folder.
    std::filesystem::path workspace;
    settings::Store config;
    // This node: identity, public key text and host name.
    trust::NodeIdentity identity;
    trust::KeySource key_source;
    std::string node_key, node_label;
    std::shared_ptr<PeerAccess> peer_access;
    std::shared_ptr<trust::GrantStore> grants;
    std::shared_ptr<mcp::Manager> mcp;
    // This node on the peer network, opened and restarted by `Peers`; null until then or when its
    // stores can't be opened.
    std::shared_ptr<p2p::Node> node;
    std::shared_ptr<session::Library> library;
    // The model screens' backend over omp and the other harnesses' accounts.
    std::shared_ptr<models::Backend> models;
    // omp's one-shot small model for digests, compaction and the advisor; null without omp.
    std::shared_ptr<const SmallModel> small;
    // The same small model as the projects library's digest call; empty without omp.
    projects::Summarize summarize;
    // Shown once the window is up: a temporary key, unreadable sessions.
    std::vector<std::string> warnings;

    // This machine's services under `data` (the platform data dir when empty).
    [[nodiscard]] static Result<std::unique_ptr<Services>> load(std::optional<std::string> folder,
                                                                std::filesystem::path data = {});
    // The central config; on failure a notice and the defaults.
    [[nodiscard]] settings::Config read_config() const;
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
    auto result = config.edit([&](settings::Config& c) { change(c); });
    if (result) return true;
    notify(QStringLiteral("Can't save the %1: %2").arg(QLatin1String(what), QString::fromStdString(result.error().to_string())));
    return false;
}

} // namespace loa::ui
