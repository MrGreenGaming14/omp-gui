#include "panel/agents_pane.hpp"

#include <QHBoxLayout>
#include <QTimer>
#include <QVBoxLayout>

#include "kit/text.hpp"
#include "kit/widgets.hpp"
#include "loa/core/value.hpp"
#include "loa/runtime/time.hpp"

namespace loa::ui {
namespace {

namespace attr = core::attr;
constexpr int TAIL_LINES = 200;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

} // namespace

std::pair<std::vector<Job>, bool> read_jobs(const core::Dom& dom, core::JobKind kind) {
    std::vector<Job> jobs;
    bool waiting = false;
    for (const auto& n : dom.iter()) {
        if (n.kind == core::ElementKind::Call && n.str_attr(attr::TOOL) == "wait") {
            const auto s = n.str_attr(attr::STATUS);
            waiting = waiting || !s || *s == "pending" || *s == "running";
        }
        if (n.kind != core::ElementKind::Job) continue;
        const auto k = n.str_attr(attr::KIND).and_then([](auto s) { return core::parse<core::JobKind>(s); });
        if (k != kind) continue;
        Job j{n.id, *k, n.str_attr(attr::STATUS).and_then([](auto s) { return core::parse<core::JobStatus>(s); }).value_or(core::JobStatus::Running)};
        const auto get = [&](std::string_view a) { return std::string(n.str_attr(a).value_or("")); };
        j.id = get(attr::ID);
        j.session = get(attr::SESSION);
        for (const auto a : {attr::TITLE, attr::AGENT, attr::COMMAND})
            if (j.label.empty()) j.label = get(a);
        if (j.label.empty()) j.label = kind == core::JobKind::Subagent ? "agent" : "shell";
        j.output = n.text;
        j.started = n.int_attr(attr::STARTED), j.ended = n.int_attr(attr::ENDED), j.exit_code = n.int_attr(attr::EXIT_CODE);
        jobs.push_back(std::move(j));
    }
    return {std::move(jobs), waiting};
}

AgentsPane::AgentsPane(core::JobKind kind, QWidget* parent) : QWidget(parent), kind_(kind) {
    setAccessibleName(kind == core::JobKind::Subagent ? QStringLiteral("agents") : QStringLiteral("jobs"));
    auto* content = new QWidget;
    rows_ = column(content, Size::m, Size::s);
    auto* box = new QVBoxLayout(this);
    box->setContentsMargins(0, 0, 0, 0);
    box->addWidget(ui::scroll(content));
    // Elapsed times advance while a job runs.
    auto* tick = new QTimer(this);
    tick->setInterval(1000);
    connect(tick, &QTimer::timeout, this, [this] {
        if (running()) rebuild();
    });
    tick->start();
    rebuild();
}

void AgentsPane::show_dom(const core::Dom* dom) {
    std::tie(jobs_, waiting_) = dom ? read_jobs(*dom, kind_) : std::pair<std::vector<Job>, bool>{};
    rebuild();
}

bool AgentsPane::running() const {
    return std::ranges::any_of(jobs_, [](const Job& j) { return j.status == core::JobStatus::Running; });
}

void AgentsPane::rebuild() {
    clear(rows_);
    const bool agents = kind_ == core::JobKind::Subagent;
    if (jobs_.empty()) {
        rows_->addWidget(empty_state(agents ? Icon::Bot : Icon::Terminal, agents ? QStringLiteral("No agents") : QStringLiteral("No background jobs"),
                                     agents ? QStringLiteral("Subagents the session starts show here") : QStringLiteral("Shell jobs the session starts show here")));
        return;
    }
    static constexpr const char* WORDS[] = {"running", "done", "failed", "cancelled"};
    const auto now = runtime::time::now_ms();
    for (const auto& j : jobs_) {
        auto* box = new QFrame;
        look(box, "card");
        auto* v = column(box, Size::s, Size::xs);
        auto* head = new QHBoxLayout;
        const bool open = open_.contains(j.node);
        auto* title = button(qs(j.label), "row", [this, n = j.node] {
            if (!open_.erase(n)) open_.insert(n);
            rebuild();
        });
        title->setIcon(qicon(open ? Icon::ChevronDown : Icon::ChevronRight, Size::caption));
        head->addWidget(title, 1);
        const bool failed = j.status == core::JobStatus::Error || (j.exit_code && *j.exit_code != 0);
        head->addWidget(label(QLatin1String(WORDS[int(j.status)]), "label", failed ? "danger" : j.status == core::JobStatus::Running ? "accent" : "muted"));
        if (j.started) head->addWidget(label(format_duration(j.ended.value_or(now) - *j.started), "label", "faint"));
        if (waiting_ && j.status == core::JobStatus::Running) head->addWidget(label(QStringLiteral("awaited"), "caption", "warn"));
        if (agents && !j.id.empty() && j.status == core::JobStatus::Running)
            head->addWidget(icon_button(Icon::ExternalLink, QStringLiteral("Open transcript"), [this, j] { Q_EMIT openSubagent(qs(j.id), qs(j.label)); }));
        if (agents && !j.session.empty())
            head->addWidget(icon_button(Icon::FileText, QStringLiteral("Open stored transcript"), [this, j] { Q_EMIT detach(qs(j.session), qs(j.label)); }));
        if (j.status == core::JobStatus::Running) head->addWidget(icon_button(Icon::Square, QStringLiteral("Stop the turn running it"), [this] { Q_EMIT cancel(); }));
        v->addLayout(head);
        if (j.exit_code && *j.exit_code != 0) v->addWidget(label(QStringLiteral("exit %1").arg(*j.exit_code), "label", "danger"));
        if (!open || j.output.empty()) {
            if (const auto last = qs(j.output).trimmed().split(QLatin1Char('\n')).last(); !last.isEmpty()) v->addWidget(label(last, "caption", "faint"));
        } else {
            QStringList lines = qs(j.output).split(QLatin1Char('\n'));
            const bool full = full_.contains(j.node);
            if (!full && lines.size() > TAIL_LINES) lines = lines.mid(lines.size() - TAIL_LINES);
            auto* out = label(lines.join(QLatin1Char('\n')), "mono");
            out->setTextFormat(Qt::PlainText);
            out->setWordWrap(true);
            v->addWidget(card(out, "well"));
            if (qs(j.output).count(QLatin1Char('\n')) > TAIL_LINES)
                v->addWidget(button(full ? QStringLiteral("Show the last lines") : QStringLiteral("Show all output"), "ghost", [this, n = j.node] {
                    if (!full_.erase(n)) full_.insert(n);
                    rebuild();
                }), 0, Qt::AlignLeft);
        }
        rows_->addWidget(box);
    }
    rows_->addStretch(1);
}

} // namespace loa::ui
