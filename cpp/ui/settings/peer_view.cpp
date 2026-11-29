// First: it declares a member named `emit`, which the Qt headers define away.
#include "loa/p2p/node.hpp"

#include "settings/peer_view.hpp"

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTimer>

#include "core/async.hpp"
#include "core/main_window.hpp"
#include "core/workbench.hpp"
#include "kit/widgets.hpp"
#include "loa/contracts/session.hpp"
#include "loa/core/schema.hpp"
#include "session/decisions.hpp"
#include "session/sessions.hpp"
#include "session/transcript.hpp"

namespace loa::ui {

namespace {

// Undelivered patches the mirror's feed may hold before it resubscribes.
constexpr std::size_t FEED_CAPACITY = 4096;
constexpr int POLL_MS = 100;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

} // namespace

PeerView::PeerView(Workbench& wb, std::shared_ptr<p2p::Node> node, std::shared_ptr<p2p::RemoteView> view, std::string peer_name)
    : wb_(wb), node_(std::move(node)), view_(std::move(view)), peer_name_(std::move(peer_name)), poll_(new QTimer(this)) {
    setAccessibleName(QStringLiteral("peer session"));
    auto* layout = column(this, Size::l, Size::s);

    QString access;
    for (auto a : view_->actions()) access += (access.isEmpty() ? QString() : QStringLiteral(", ")) + qs(trust::as_str(a));
    std::string harness = "harness";
    {
        auto [dom, sub] = view_->writer()->subscribe(bus::Policy::coalescing(FEED_CAPACITY));
        dom_ = std::move(dom);
        feed_.emplace(std::move(sub));
    }
    if (const auto* root = dom_.root())
        if (auto h = root->str_attr(core::attr::HARNESS)) harness = std::string(*h);
    title_ = label({}, "title");
    auto* titles = new QWidget;
    auto* stack = column(titles, Size::xs, Size::xs);
    stack->setContentsMargins(0, 0, 0, 0);
    stack->addWidget(title_);
    stack->addWidget(label(qs(peer_name_) + QStringLiteral(" · ") + qs(harness) + QStringLiteral(" · ") +
                               (access.isEmpty() ? QStringLiteral("some prompts") : access),
                           "caption", "muted"));
    auto* bar = new QHBoxLayout;
    bar->addWidget(titles, 1);
    if (view_->can(trust::Action::fork))
        bar->addWidget(button(QStringLiteral("Fork to this node"), "secondary", [this] { fork(); }));
    bar->addWidget(icon_button(Icon::X, QStringLiteral("Close"), [this] {
        if (wb_.window) wb_.window->close_screen();
    }));
    layout->addLayout(bar);

    transcript_ = new Transcript;
    transcript_->set_read_only(true);
    transcript_->decision_card = [this](const core::Dom& dom, core::NodeId id) { return decision_card(dom, id); };
    connect(transcript_, &Transcript::rewindRequested, this, [] {
        notify(QStringLiteral("Only the owner rewinds this session; fork it to rewind a copy on this node"));
    });
    layout->addWidget(transcript_, 1);

    notice_ = label({}, "caption", "muted");
    notice_->setWordWrap(true);
    input_ = new QLineEdit;
    input_->setAccessibleName(QStringLiteral("prompt"));
    input_->setPlaceholderText(QStringLiteral("Prompt %1's harness").arg(qs(peer_name_)));
    send_ = icon_button(Icon::ArrowUp, QStringLiteral("Send"), [this] { send(); });
    connect(input_, &QLineEdit::returnPressed, this, [this] { send(); });
    auto* footer = new QHBoxLayout;
    footer->addWidget(notice_, 1);
    footer->addWidget(input_, 1);
    footer->addWidget(send_);
    layout->addLayout(footer);

    reload();
    connect(poll_, &QTimer::timeout, this, [this] { poll(); });
    poll_->start(POLL_MS);
}

PeerView::~PeerView() = default;

bool PeerView::follows(std::string_view peer, std::string_view session) const {
    return !ended_ && view_->peer().to_string() == peer && view_->session() == session;
}

void PeerView::reload() {
    transcript_->load(dom_);
    retitle();
    set_footer();
}

void PeerView::retitle() {
    const auto summary = contracts::SessionSummary::from_dom(dom_, false);
    title_->setText(summary && !summary->title.empty() ? qs(summary->title) : QStringLiteral("Session ") + qs(view_->session()));
}

void PeerView::set_footer() {
    const bool drive = !ended_ && view_->can(trust::Action::drive);
    if (ended_) notice_->setText(QStringLiteral("No longer following %1: %2").arg(qs(peer_name_), qs(*ended_)));
    else if (!drive) notice_->setText(QStringLiteral("View only: %1's grant doesn't let this node prompt or answer").arg(qs(peer_name_)));
    notice_->setVisible(!drive);
    input_->setVisible(drive);
    send_->setVisible(drive);
    input_->setEnabled(!sending_);
    send_->setEnabled(!sending_);
}

// Applies what the mirror published since the last tick; notes when it stopped following the owner.
void PeerView::poll() {
    if (!ended_)
        if (auto why = view_->ended()) {
            ended_ = std::move(*why);
            poll_->stop();
            transcript_->load(dom_);
            return set_footer();
        }
    for (int guard = 0; feed_ && guard < static_cast<int>(FEED_CAPACITY); ++guard) {
        auto event = feed_->try_recv();
        if (!event) {
            if (feed_->ended()) feed_.reset();
            return;
        }
        if (std::holds_alternative<bus::event::Lagged>(*event)) {
            auto [dom, sub] = view_->writer()->subscribe(bus::Policy::coalescing(FEED_CAPACITY));
            dom_ = std::move(dom);
            feed_.emplace(std::move(sub));
            reload();
            continue;
        }
        std::shared_ptr<const core::Patch> patch;
        if (auto* p = std::get_if<bus::event::Patch>(&*event)) patch = p->patch;
        else if (auto* a = std::get_if<bus::Appends>(&*event))
            patch = std::make_shared<core::Patch>(core::Patch{a->first_seq, a->node, a->ts, core::op::Append{a->text}});
        if (!patch || patch->seq <= dom_.seq()) continue;
        if (auto applied = bus::apply_to(std::move(*event), dom_); !applied || !*applied) {
            // The copy fell out of step: take the mirror's DOM.
            dom_ = view_->writer()->with_dom([](const core::Dom& dom) { return dom; });
            reload();
            continue;
        }
        transcript_->apply(dom_, *patch);
        if (!std::holds_alternative<core::op::Append>(patch->op)) retitle();
    }
}

void PeerView::send() {
    const auto text = input_->text().trimmed();
    if (text.isEmpty() || sending_ || ended_ || !view_->can(trust::Action::drive)) return;
    sending_ = true;
    set_footer();
    async(this, [view = view_, t = text.toStdString()] { return view->prompt(t); }, [this](p2p::Result<> r) {
        sending_ = false;
        if (r) input_->clear();
        else notify(QStringLiteral("%1 didn't take the prompt: %2").arg(qs(peer_name_), qs(r.error().to_string())));
        set_footer();
    });
}

void PeerView::fork() {
    async(this, [node = node_, peer = view_->peer().to_string(), id = view_->session()] { return node->fork_remote(peer, id); },
          [this](p2p::Result<std::string> r) {
              if (!r) return notify(QStringLiteral("Fork: ") + qs(r.error().to_string()));
              if (wb_.sessions) wb_.sessions->open(*r);
              notify(QStringLiteral("Forked into a session on this node; it runs on this node's harness and keys"));
          });
}

// A decision of the owner's session: what it asks, and its options when this node may answer.
QWidget* PeerView::decision_card(const core::Dom& dom, core::NodeId id) {
    auto* body = new QWidget;
    auto* box = column(body, Size::xs, Size::s);
    box->setContentsMargins(0, 0, 0, 0);
    const auto decision = Decision::read(dom, id);
    if (!decision) {
        box->addWidget(label(QStringLiteral("Decision no longer available"), "body", "muted"));
        return card(body);
    }
    box->addWidget(label(qs(decision->title.value_or("Decision")), "label"));
    if (!decision->body.empty()) {
        auto* text = label(qs(decision->body), "mono");
        text->setWordWrap(true);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse);
        box->addWidget(text);
    }
    if (decision->status != core::DecisionStatus::Waiting) {
        const auto said = answer_summary(decision->kind, decision->answer);
        box->addWidget(label(said.empty() ? QStringLiteral("Skipped") : qs(said), "caption", "muted"));
        return card(body);
    }
    if (ended_ || !view_->can(trust::Action::drive) || decision->kind == core::DecisionKind::Form) {
        box->addWidget(label(QStringLiteral("Waiting for %1 to answer").arg(qs(peer_name_)), "caption", "muted"));
        return card(body);
    }
    auto* options = new QHBoxLayout;
    for (const auto& [text, value] : decision->buttons())
        options->addWidget(button(qs(text), "secondary", [this, id, value] {
            async(this, [view = view_, id, value] { return view->answer(id, {value}, std::nullopt); }, [this](p2p::Result<> r) {
                if (!r) notify(QStringLiteral("%1 didn't take the answer: %2").arg(qs(peer_name_), qs(r.error().to_string())));
            });
        }));
    options->addStretch(1);
    box->addLayout(options);
    return card(body);
}

} // namespace loa::ui
