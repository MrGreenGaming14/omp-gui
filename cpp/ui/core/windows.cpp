#include "core/windows.hpp"

#include <map>

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QTimer>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "kit/widgets.hpp"
#include "session/runtime.hpp"
#include "session/transcript.hpp"

namespace loa::ui {
namespace {

std::map<QString, QPointer<QWidget>>& windows() {
    static std::map<QString, QPointer<QWidget>> open;
    return open;
}

// The window of `key` when one is open (raised), else a new one.
QWidget* window_for(const QString& key, const QString& title, bool& fresh) {
    auto& w = windows()[key];
    fresh = !w;
    if (w) return w->raise(), w->activateWindow(), w.data();
    w = new QWidget(nullptr, Qt::Window);
    w->setAttribute(Qt::WA_DeleteOnClose);
    w->setWindowTitle(QStringLiteral("%1 — Loa").arg(title));
    w->resize(theme().size(Size::detach_width), theme().size(Size::window_height));
    return w;
}

} // namespace

void open_transcript_window(Workbench&, const QString& key, const QString& title, core::Dom dom) {
    bool fresh = false;
    auto* w = window_for(key, title, fresh);
    if (!fresh) return;
    auto* box = column(w, Size::xs, Size::xs);
    auto* transcript = new Transcript;
    transcript->set_read_only(true);
    auto held = std::make_shared<core::Dom>(std::move(dom));
    transcript->load(*held);
    box->addWidget(transcript);
    QObject::connect(transcript, &QObject::destroyed, [held] {});
    w->show();
}

void open_subagent_window(Workbench& wb, const bus::SessionId& session, const QString& id, const QString& title) {
    bool fresh = false;
    auto* w = window_for(session.str().c_str() + QStringLiteral("/") + id, title, fresh);
    if (!fresh) return;
    auto* box = column(w, Size::xs, Size::xs);
    auto* transcript = new Transcript(w);
    transcript->set_read_only(true);
    box->addWidget(transcript, 1);
    auto* status = label({}, "label", "muted");
    box->addWidget(status);
    auto* row = new QHBoxLayout;
    auto* input = new QLineEdit;
    input->setPlaceholderText(QStringLiteral("Message this subagent"));
    row->addWidget(input, 1);
    box->addLayout(row);
    auto dom = std::make_shared<core::Dom>();
    auto* poll = new QTimer(w);
    const auto read = [&wb, session, id = id.toStdString(), transcript, status, input, poll, dom, w] {
        const auto* s = wb.runtime.get(session.as_str());
        if (!s || !s->harness) return status->setText(QStringLiteral("The parent session no longer runs")), poll->stop();
        auto call = [](HarnessPtr h, std::string id) -> contracts::Awaitable<contracts::Result<contracts::SubagentTranscript>> {
            co_return co_await h->subagent_transcript(std::move(id));
        };
        spawn(w, call(s->harness, id), [=](contracts::Result<contracts::SubagentTranscript> r) {
            if (!r) return status->setText(QString::fromStdString(r.error().message())), poll->stop();
            *dom = std::move(r->dom);
            transcript->load(*dom);
            input->setEnabled(r->addressable);
            status->setText(r->addressable ? QString() : QStringLiteral("This subagent no longer takes messages"));
            if (!r->addressable) poll->stop();
        });
    };
    poll->setInterval(1000);
    QObject::connect(poll, &QTimer::timeout, w, read);
    QObject::connect(input, &QLineEdit::returnPressed, w, [&wb, session, id = id.toStdString(), input, read] {
        const auto text = input->text().trimmed().toStdString();
        if (text.empty()) return;
        input->clear();
        wb.runtime.call(session, "Message the subagent", [id, text](contracts::HarnessSession& h) { return h.message_subagent(id, text); },
                        [read](bool) { read(); });
    });
    read();
    poll->start();
    w->show();
}

} // namespace loa::ui
