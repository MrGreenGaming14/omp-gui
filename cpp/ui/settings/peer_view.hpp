#pragma once

// A peer's session opened from Recents: a live, read-only mirror of the owner's transcript kept
// current over `omp/session/1`, with its decision cards, a prompt box and answers when the grant
// allows driving, and Fork when it allows forking. Shown as the center screen `peer-session`.

#include <memory>
#include <optional>
#include <string>

#include <QWidget>

#include "loa/bus/bus.hpp"
#include "loa/core/dom.hpp"

class QLabel;
class QLineEdit;
class QPushButton;
class QTimer;

// Declared, not included: `loa/p2p/node.hpp` has a member named `emit`, which Qt defines away.
namespace loa::p2p {
class Node;
class RemoteView;
} // namespace loa::p2p

namespace loa::ui {

struct Workbench;
class Transcript;

class PeerView : public QWidget {
  public:
    PeerView(Workbench& wb, std::shared_ptr<p2p::Node> node, std::shared_ptr<p2p::RemoteView> view, std::string peer_name);
    ~PeerView() override;

    // Whether this follows `session` of `peer` and still does.
    [[nodiscard]] bool follows(std::string_view peer, std::string_view session) const;

  private:
    void poll();
    void reload();
    void retitle();
    void set_footer();
    void send();
    void fork();
    QWidget* decision_card(const core::Dom& dom, core::NodeId id);

    Workbench& wb_;
    std::shared_ptr<p2p::Node> node_;
    std::shared_ptr<p2p::RemoteView> view_;
    std::string peer_name_;
    core::Dom dom_;
    std::optional<bus::Subscription> feed_;
    std::optional<std::string> ended_;
    bool sending_ = false;
    QTimer* poll_;
    QLabel* title_;
    Transcript* transcript_;
    QLabel* notice_;
    QLineEdit* input_;
    QPushButton* send_;
};

} // namespace loa::ui
