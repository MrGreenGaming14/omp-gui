#include "session/transcript.hpp"

#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QScrollBar>
#include <QShortcut>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "kit/text.hpp"
#include "kit/widgets.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/value.hpp"
#include "session/prose.hpp"

namespace loa::ui {
namespace {

namespace attr = core::attr;
using core::ElementKind;
constexpr std::size_t MAX_LINES = 40, MAX_BYTES = 6'000;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

template <class E>
std::optional<E> attr_enum(const core::Node& n, std::string_view name) {
    return n.str_attr(name).and_then([](std::string_view s) { return core::parse<E>(s); });
}

// Past-tense verb and nouns of `tool`: ("Read", "file", "files").
std::tuple<std::string_view, std::string_view, std::string_view> tool_words(std::string_view tool) {
    struct Verb { std::initializer_list<std::string_view> names; std::string_view verb, one, many; };
    static const Verb VERBS[] = {
        {{"read", "read_file", "view"}, "Read", "file", "files"},
        {{"edit", "multiedit", "apply_patch", "ast_edit"}, "Edited", "file", "files"},
        {{"write", "write_file"}, "Wrote", "file", "files"},
        {{"bash", "shell", "exec", "exec_command"}, "Ran", "command", "commands"},
        {{"grep", "search"}, "Searched", "pattern", "patterns"},
        {{"glob", "find", "ls"}, "Listed", "pattern", "patterns"},
        {{"fetch", "webfetch", "web_fetch"}, "Fetched", "page", "pages"},
        {{"websearch", "web_search"}, "Searched the web for", "query", "queries"},
        {{"task", "agent"}, "Ran", "agent", "agents"},
    };
    const auto lower = qs(tool).toLower().toStdString();
    for (const auto& v : VERBS)
        for (const auto n : v.names)
            if (lower == n) return {v.verb, v.one, v.many};
    return {tool, "call", "calls"};
}

bool failed(const core::Dom& dom, const core::Node& call) {
    if (attr_enum<core::CallStatus>(call, attr::STATUS) == core::CallStatus::Error) return true;
    for (const auto* r : dom.children_of_kind(call.id, ElementKind::Result))
        if (r->bool_attr(attr::IS_ERROR) == true) return true;
    return false;
}

// The start (or, `tail`, the end) of `text`, at most MAX_LINES lines and MAX_BYTES bytes, and the bytes left out.
std::pair<QString, std::size_t> bounded(std::string_view text, bool tail) {
    QString s = qs(text);
    QStringList lines = s.split(QLatin1Char('\n'));
    if (lines.size() > qsizetype(MAX_LINES)) lines = tail ? lines.mid(lines.size() - MAX_LINES) : lines.mid(0, MAX_LINES);
    QString shown = lines.join(QLatin1Char('\n'));
    if (shown.size() > qsizetype(MAX_BYTES)) shown = tail ? shown.right(MAX_BYTES) : shown.left(MAX_BYTES);
    return {shown, text.size() - std::min(text.size(), std::size_t(shown.toUtf8().size()))};
}

QWidget* block(std::string_view text, bool tail, bool error) {
    auto [shown, left] = bounded(text, tail);
    auto* well = new QFrame;
    look(well, "well");
    auto* box = column(well, Size::s, Size::xs);
    auto* l = label(shown, "mono", error ? "danger" : nullptr);
    l->setTextFormat(Qt::PlainText);
    l->setWordWrap(true);
    box->addWidget(l);
    if (left > 0) box->addWidget(label(QStringLiteral("\u2026 %1 more").arg(format_bytes(left)), "label", "muted"));
    return well;
}

QLabel* muted(const QString& s, const char* size = "body") { return label(s, size, "muted"); }

QHBoxLayout* line(QWidget* w) {
    auto* h = new QHBoxLayout(w);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(theme().size(Size::s));
    return h;
}

struct Flattener {
    const core::Dom& dom;
    core::NodeId top;
    std::vector<Row>& out;

    void run(const core::Node& node) {
        RowKind kind{};
        switch (node.kind) {
        case ElementKind::Turn:
            for (const auto* c : dom.children(node.id)) run(*c);
            return;
        case ElementKind::Call: return call(node);
        case ElementKind::Message: {
            const auto role = attr_enum<core::Role>(node, attr::ROLE);
            kind = role == core::Role::User     ? RowKind::User
                   : role == core::Role::System ? RowKind::System
                   : attr_enum<core::MessageKind>(node, attr::KIND) == core::MessageKind::Thinking ? RowKind::Thinking
                                                                                                    : RowKind::Assistant;
            break;
        }
        case ElementKind::Decision: kind = RowKind::Decision; break;
        case ElementKind::Job: kind = RowKind::Job; break;
        case ElementKind::Todo: kind = RowKind::Todo; break;
        case ElementKind::Surface: kind = RowKind::Surface; break;
        case ElementKind::Compaction: kind = RowKind::Compaction; break;
        case ElementKind::Ext: {
            // Harness slash commands are composer data; omp's subagent progress is the Agents tab's.
            const auto type = node.str_attr(attr::TYPE);
            if (type == "available_commands_update" || (node.str_attr(attr::HARNESS) == "omp" && type == "subagent_progress")) return;
            kind = RowKind::Ext;
            break;
        }
        default: return;
        }
        out.push_back(Row{node.id, top, kind, {}});
        for (const auto* c : dom.children(node.id)) run(*c);
    }
    void call(const core::Node& node) {
        Row* last = out.empty() ? nullptr : &out.back();
        const auto* first = last && last->kind == RowKind::Calls && last->top == top ? dom.get(last->calls.front()) : nullptr;
        if (first && first->str_attr(attr::TOOL) == node.str_attr(attr::TOOL)) last->calls.push_back(node.id);
        else out.push_back(Row{node.id, top, RowKind::Calls, {node.id}});
        for (const auto* c : dom.children(node.id))
            if (c->kind != ElementKind::Input && c->kind != ElementKind::Result && c->kind != ElementKind::Usage) run(*c);
    }
};

// The child of `<session>` holding `id`.
std::optional<core::NodeId> top_of(const core::Dom& dom, core::NodeId id) {
    const auto* top = dom.get(id);
    if (!top || top->kind == ElementKind::Session) return std::nullopt;
    for (const auto* a : dom.ancestors(id)) {
        if (a->kind == ElementKind::Session) return top->id;
        top = a;
    }
    return std::nullopt;
}

} // namespace

std::vector<Row> flatten(const core::Dom& dom) {
    std::vector<Row> out;
    if (const auto* root = dom.root())
        for (const auto* top : dom.children(root->id)) Flattener{dom, top->id, out}.run(*top);
    return out;
}

CallSummary summarize(const core::Dom& dom, const std::vector<core::NodeId>& calls) {
    using S = CallSummary::Status;
    std::vector<const core::Node*> nodes;
    for (const auto id : calls)
        if (const auto* n = dom.get(id)) nodes.push_back(n);
    const auto tool = nodes.empty() ? std::string_view() : nodes.front()->str_attr(attr::TOOL).value_or("");
    const auto [verb, one, many] = tool_words(tool);
    const auto title = nodes.empty() ? std::nullopt : nodes.front()->str_attr(attr::TITLE);
    CallSummary s;
    if (title && nodes.size() == 1) s.label = std::string(verb) + " " + std::string(*title);
    else if (nodes.size() == 1 && verb == tool) s.label = std::string(tool);
    else s.label = std::format("{} {} {}", verb, nodes.size(), nodes.size() == 1 ? one : many);
    bool running = false, timed = true;
    std::size_t cancelled = 0;
    std::int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (const auto* c : nodes) {
        const auto status = attr_enum<core::CallStatus>(*c, attr::STATUS);
        if (!status || *status == core::CallStatus::Pending || *status == core::CallStatus::Running) running = true;
        else if (*status == core::CallStatus::Cancelled) ++cancelled;
        s.failed += failed(dom, *c) ? 1 : 0;
        const auto a = c->int_attr(attr::STARTED), b = c->int_attr(attr::ENDED);
        if (a && b) lo = std::min(lo, *a), hi = std::max(hi, *b);
        else timed = false;
    }
    s.status = running ? S::Running : s.failed > 0 ? S::Error : cancelled > 0 && cancelled == nodes.size() ? S::Cancelled : S::Done;
    if (timed && !running && !nodes.empty()) s.duration_ms = std::max<std::int64_t>(hi - lo, 0);
    return s;
}

Transcript::Transcript(QWidget* parent) : QScrollArea(parent) {
    setAccessibleName(QStringLiteral("transcript"));
    setFrameShape(QFrame::NoFrame);
    setWidgetResizable(true);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* content = new QWidget;
    column_ = column(content, Size::l, Size::m);
    column_->addStretch(1);
    setWidget(content);
    jump_ = button(QStringLiteral("Jump to latest \u2193"), "primary", [this] { verticalScrollBar()->setValue(verticalScrollBar()->maximum()); }, this);
    jump_->hide();
    // Following tracks whether the user left the bottom; growth while following re-pins it.
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        auto* bar = verticalScrollBar();
        following_ = bar->value() >= bar->maximum() - theme().size(Size::s);
        jump_->setVisible(!following_);
        place_jump();
    });
    connect(verticalScrollBar(), &QScrollBar::rangeChanged, this, [this](int, int max) {
        if (following_) verticalScrollBar()->setValue(max);
        jump_->setVisible(!following_);
        place_jump();
    });
    // Ctrl+C copies the selection of whichever transcript label holds it.
    auto* copy = new QShortcut(QKeySequence::Copy, this, nullptr, nullptr, Qt::WidgetWithChildrenShortcut);
    connect(copy, &QShortcut::activated, this, [this] {
        auto* focused = qobject_cast<QLabel*>(QApplication::focusWidget());
        if (focused && focused->hasSelectedText()) return QGuiApplication::clipboard()->setText(focused->selectedText());
        for (auto* l : widget()->findChildren<QLabel*>())
            if (l->hasSelectedText()) return QGuiApplication::clipboard()->setText(l->selectedText());
    });
}

void Transcript::place_jump() {
    jump_->adjustSize();
    const auto r = viewport()->geometry();
    jump_->move(r.center().x() - jump_->width() / 2, r.bottom() - jump_->height() - int(theme().size(Size::m)));
    jump_->raise();
}

void Transcript::resizeEvent(QResizeEvent* e) {
    QScrollArea::resizeEvent(e);
    place_jump();
}

void Transcript::load(const core::Dom& dom) {
    const auto* root = dom.root();
    const auto id = root ? root->str_attr(attr::ID) : std::nullopt;
    const bool other = !id || session_ != std::string(*id);
    session_ = id ? std::optional(std::string(*id)) : std::nullopt;
    if (other) expanded_.clear();
    rebuild(dom, std::nullopt);
    if (other) following_ = true, verticalScrollBar()->setValue(verticalScrollBar()->maximum());
}

void Transcript::apply(const core::Dom& dom, const core::Patch& patch) {
    if (auto top = top_of(dom, patch.node)) rebuild(dom, top);
    else rebuild(dom, std::nullopt);
}

void Transcript::toggle(core::NodeId key) {
    if (!expanded_.erase(key)) expanded_.insert(key);
    if (dom_) rebuild(*dom_, std::nullopt);
}

// Replaces the widgets of `top`'s rows (every row without one), keeping the others.
void Transcript::rebuild(const core::Dom& dom, std::optional<core::NodeId> top) {
    dom_ = &dom;
    auto rows = flatten(dom);
    std::map<core::NodeId, QWidget*> keep;
    for (auto& [key, w] : widgets_) {
        const bool stale = !top || std::ranges::any_of(rows_, [&](const Row& r) { return r.key == key && r.top == *top; }) ||
                           std::ranges::none_of(rows, [&](const Row& r) { return r.key == key; });
        if (stale) { if (w) w->deleteLater(); }
        else keep.emplace(key, w);
    }
    widgets_ = std::move(keep);
    rows_ = std::move(rows);
    while (column_->count() > 1) column_->takeAt(0);
    int at = 0;
    for (const auto& row : rows_) {
        auto& w = widgets_[row.key];
        if (!w || (top && row.top == *top)) {
            // A kept widget whose row moved into `top` (a message re-parented under a new turn) is replaced, not leaked.
            if (w) w->deleteLater();
            w = view(dom, row);
            // A row never widens the column past the viewport: wide content wraps or clips inside it.
            if (w) w->setSizePolicy(QSizePolicy::Ignored, w->sizePolicy().verticalPolicy());
        }
        if (w) column_->insertWidget(at++, w);
    }
}

QWidget* Transcript::foldable(const QString& title, const std::vector<QWidget*>& parts, core::NodeId key, QWidget* body) {
    auto* box = new QWidget;
    auto* v = new QVBoxLayout(box);
    v->setContentsMargins(0, 0, 0, 0);
    auto* head = button({}, "row", [this, key] { toggle(key); });
    head->setAccessibleName(title);
    auto* h = line(head);
    h->setContentsMargins(theme().size(Size::s), theme().size(Size::xs), theme().size(Size::s), theme().size(Size::xs));
    for (auto* p : parts) p->setAttribute(Qt::WA_TransparentForMouseEvents), h->addWidget(p);
    auto* chevron = new QLabel;
    chevron->setPixmap(pixmap(body ? Icon::ChevronDown : Icon::ChevronRight, Size::caption, Role::text3));
    h->addWidget(chevron);
    h->addStretch(1);
    head->setMinimumHeight(h->sizeHint().height());
    v->addWidget(head);
    if (body) {
        body->setContentsMargins(theme().size(Size::l), 0, 0, 0);
        v->addWidget(body);
    }
    return box;
}

QWidget* Transcript::view(const core::Dom& dom, const Row& row) {
    const auto* node = dom.get(row.key);
    if (!node) return nullptr;
    const bool open = expanded_.contains(row.key);
    const auto copy_button = [](std::string text) {
        return icon_button(Icon::Files, QStringLiteral("Copy message"), [text] { QGuiApplication::clipboard()->setText(qs(text)); });
    };
    switch (row.kind) {
    case RowKind::User: {
        auto* w = new QWidget;
        auto* h = line(w);
        h->addStretch(1);
        auto* bubble = new QFrame;
        look(bubble, "raised");
        bubble->setAccessibleName(QStringLiteral("user message"));
        bubble->setMaximumWidth(theme().size(Size::composer_width));
        auto* b = column(bubble, Size::s, Size::xs);
        auto* text = label(qs(node->text));
        text->setTextFormat(Qt::PlainText);
        text->setWordWrap(true);
        b->addWidget(text);
        auto* actions = new QHBoxLayout;
        actions->addStretch(1);
        if (!read_only_) actions->addWidget(button(QStringLiteral("Rewind"), "ghost", [this, id = node->id] { Q_EMIT rewindRequested(id); }));
        actions->addWidget(copy_button(node->text));
        b->addLayout(actions);
        h->addWidget(bubble);
        return w;
    }
    case RowKind::Assistant: {
        auto* w = new QWidget;
        auto* v = column(w, Size::xs, Size::xs);
        v->setContentsMargins(0, 0, 0, 0);
        auto prose = std::make_shared<Prose>(render_markdown(node->text));
        auto* text = label(prose->html);
        text->setTextFormat(Qt::RichText);
        text->setWordWrap(true);
        text->setTextInteractionFlags(Qt::TextBrowserInteraction);
        text->setOpenExternalLinks(false);
        connect(text, &QLabel::linkActivated, text, [prose](const QString& link) {
            if (link.startsWith(QStringLiteral("copy:"))) {
                const auto i = link.mid(5).toULongLong();
                if (i < prose->code.size()) QGuiApplication::clipboard()->setText(qs(prose->code[i]));
            } else {
                QDesktopServices::openUrl(QUrl(link));
            }
        });
        v->addWidget(text);
        const auto status = attr_enum<core::MessageStatus>(*node, attr::STATUS);
        if (status == core::MessageStatus::Cancelled) v->addWidget(muted(QStringLiteral("[interrupted]")));
        if (status == core::MessageStatus::Error) v->addWidget(label(QStringLiteral("Failed"), "label", "danger"));
        if (!node->text.empty()) v->addWidget(copy_button(node->text), 0, Qt::AlignLeft);
        return w;
    }
    case RowKind::System: {
        auto* l = muted(qs(node->text), "label");
        l->setWordWrap(true);
        return l;
    }
    case RowKind::Thinking:
    case RowKind::Compaction: {
        QString title;
        if (row.kind == RowKind::Thinking) {
            title = attr_enum<core::MessageStatus>(*node, attr::STATUS) == core::MessageStatus::Streaming ? QStringLiteral("Thinking\u2026")
                                                                                                          : QStringLiteral("Thought");
        } else {
            const auto* covers = node->attr(attr::COVERS);
            const auto n = covers && covers->as_list() ? covers->as_list()->size() : 0;
            title = n == 0 ? QStringLiteral("Conversation compacted") : QStringLiteral("Compacted %1 turn%2").arg(n).arg(n == 1 ? "" : "s");
        }
        QLabel* body = nullptr;
        if (open) body = muted(qs(node->text), "label"), body->setWordWrap(true);
        return foldable(title, {muted(title)}, row.key, body);
    }
    case RowKind::Calls: {
        const auto s = summarize(dom, row.calls);
        using S = CallSummary::Status;
        auto* icon = new QLabel;
        icon->setPixmap(pixmap(Icon::FileText, Size::body, s.status == S::Error ? Role::danger : Role::text2));
        std::vector<QWidget*> parts{icon, muted(qs(s.label))};
        if (s.status == S::Running) parts.push_back(muted(QStringLiteral("running\u2026")));
        else if (s.duration_ms) parts.push_back(muted(format_duration(*s.duration_ms)));
        if (s.failed > 0) parts.push_back(label(QStringLiteral("%1 failed").arg(s.failed), "body", "danger"));
        if (s.status == S::Cancelled) parts.push_back(muted(QStringLiteral("cancelled")));
        QWidget* body = nullptr;
        if (open) {
            body = new QWidget;
            auto* v = column(body, Size::xs, Size::s);
            v->setContentsMargins(0, 0, 0, 0);
            for (const auto id : row.calls) {
                const auto* call = dom.get(id);
                if (!call) continue;
                const auto tool = call->str_attr(attr::TOOL).value_or("");
                const auto title = call->str_attr(attr::TITLE);
                v->addWidget(label(qs(title ? std::string(std::get<0>(tool_words(tool))) + " " + std::string(*title) : std::string(tool)), "label"));
                for (const auto* part : dom.children(call->id)) {
                    if (part->kind != ElementKind::Input && part->kind != ElementKind::Result) continue;
                    const bool error = part->bool_attr(attr::IS_ERROR) == true;
                    v->addWidget(label(part->kind == ElementKind::Input ? QStringLiteral("Input") : error ? QStringLiteral("Error") : QStringLiteral("Result"),
                                       "caption", error ? "danger" : "muted"));
                    v->addWidget(block(part->text, false, error));
                }
                if (attr_enum<core::CallStatus>(*call, attr::STATUS) == core::CallStatus::Error &&
                    dom.children_of_kind(call->id, ElementKind::Result).empty())
                    v->addWidget(label(QStringLiteral("Failed"), "label", "danger"));
            }
        }
        return foldable(qs(s.label), parts, row.key, body);
    }
    case RowKind::Job: {
        const bool agent = attr_enum<core::JobKind>(*node, attr::KIND) == core::JobKind::Subagent;
        std::string_view name;
        for (const auto a : {attr::TITLE, attr::COMMAND, attr::AGENT})
            if (const auto v = node->str_attr(a); v && name.empty()) name = *v;
        const auto status = attr_enum<core::JobStatus>(*node, attr::STATUS).value_or(core::JobStatus::Running);
        static constexpr const char* WORDS[] = {"running\u2026", "done", "failed", "cancelled"};
        const bool bad = status == core::JobStatus::Error;
        auto* icon = new QLabel;
        icon->setPixmap(pixmap(agent ? Icon::Cpu : Icon::Terminal, Size::body, bad ? Role::danger : Role::text2));
        std::vector<QWidget*> parts{icon, muted(agent ? QStringLiteral("Agent") : QStringLiteral("Shell")), label(qs(name), "mono"),
                                    muted(QString::fromUtf8(WORDS[int(status)]))};
        if (const auto code = node->int_attr(attr::EXIT_CODE); code && *code != 0)
            parts.push_back(label(QStringLiteral("exit %1").arg(*code), "body", "danger"));
        return foldable(qs(name), parts, row.key, open && !node->text.empty() ? block(node->text, true, bad) : nullptr);
    }
    case RowKind::Todo: {
        static constexpr std::string_view MARKS[] = {"\u2610", "\u25d0", "\u2611", "\u2612"};
        const auto state = attr_enum<core::TodoState>(*node, attr::STATE).value_or(core::TodoState::Pending);
        const bool done = state == core::TodoState::Done || state == core::TodoState::Cancelled;
        return label(qs(MARKS[int(state)]) + QLatin1Char(' ') + qs(node->text), "body", done ? "muted" : nullptr);
    }
    case RowKind::Surface: {
        const auto name = node->str_attr(attr::NAME).or_else([&] { return node->str_attr(attr::URI); }).value_or("");
        return muted(QStringLiteral("Surface %1 %2").arg(qs(name), qs(node->str_attr(attr::MODE).value_or(""))));
    }
    case RowKind::Ext: {
        const auto harness = qs(node->str_attr(attr::HARNESS).value_or(""));
        const auto type = qs(node->str_attr(attr::TYPE).value_or("event"));
        const std::string_view raw = node->text.empty() ? node->str_attr(attr::RAW).value_or("") : std::string_view(node->text);
        auto* icon = new QLabel;
        icon->setPixmap(pixmap(Icon::Wrench, Size::body, Role::text2));
        return foldable(harness + QLatin1Char(' ') + type, {icon, muted(harness), muted(type)}, row.key, open ? block(raw, false, false) : nullptr);
    }
    case RowKind::Decision: return decision_card ? decision_card(dom, row.key) : nullptr;
    }
    return nullptr;
}

} // namespace loa::ui
