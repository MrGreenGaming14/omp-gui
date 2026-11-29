#pragma once

// This node on the peer network: its key and endpoint (UDP, TCP fallback on `[network] port`), LAN and
// tailnet discovery, the peers and nearby nodes, grants given (with the form issuing one) and received,
// and what peers share with this node: their sessions (listed in Recents, prompted or forked) and
// folders (browsed, files opened and with write access saved). Peers' prompts and answers to this
// node's sessions are carried out here.

// First: it declares a member named `emit`, which the Qt headers define away.
#include "loa/p2p/node.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <QPointer>
#include <QWidget>
class QTimer;
class QVBoxLayout;

namespace loa::ui {

struct Workbench;
class PeerView;

class Peers : public QWidget {
  public:
    explicit Peers(Workbench& wb);
    ~Peers() override;

    // Null when its stores couldn't be opened; the reason was shown.
    [[nodiscard]] const std::shared_ptr<p2p::Node>& node() const noexcept { return node_; }
    // Probes every peer and re-reads the node.
    void refresh();
    // Stops the node and opens it again with the saved `[network]` settings.
    void restart();
    // Opens `<node key>:<session id>` of a peer's sessions in the center, following it live.
    void open_session(std::string_view key);

  private:
    void open();
    void register_commands();
    void poll();
    void on_event(p2p::NodeEvent event);
    void publish();
    void load_resources();
    void rebuild();
    // Runs `job` (blocking on the network) off the GUI thread; a failure becomes a notice.
    void run(QString what, std::function<p2p::Result<QString>(p2p::Node&)> job);
    void ask(const QString& question, std::function<void()> yes);
    void browse(const p2p::SharedFolder& folder);

    QWidget* node_card();
    QWidget* peer_list();
    QWidget* peer_row(const p2p::PeerInfo& peer);
    QWidget* nearby_list();
    QWidget* add_form();
    QWidget* shared_list();
    QWidget* grants_given();
    QWidget* grant_form();
    QWidget* grants_received();

    Workbench& wb_;
    std::shared_ptr<p2p::Node> node_;
    std::optional<p2p::NodeEvents> events_;
    QTimer* poll_;
    bool queued_ = false;
    QString filter_;
    // Peer list order: name, online first, recently seen, app version.
    int sort_ = 0;
    QVBoxLayout* body_;
    // The scroll offset a burst of rebuilds restores once its layout settles.
    std::optional<int> restore_;
    // The peer whose grants the form writes, and the peer being renamed.
    std::string selected_, renaming_;
    // Recents ids of the peers' sessions listed in the sidebar.
    std::vector<std::string> listed_;
    // The peer's session shown last, kept while it follows the owner.
    QPointer<PeerView> peer_view_;
};

// The Peers section for `SettingsHost`: `wb.peers`, made when the app has none.
[[nodiscard]] QWidget* peers_section(Workbench& wb);

} // namespace loa::ui
