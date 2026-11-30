#include "session/composer.hpp"

#include <QClipboard>
#include <QDragEnterEvent>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QLinearGradient>
#include <QMenu>
#include <QPainter>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSyntaxHighlighter>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "kit/text.hpp"
#include "loa/runtime/fs.hpp"
#include "kit/theme.hpp"
#include "kit/widgets.hpp"
#include "loa/core/value.hpp"
#include "loa/runtime/util.hpp"
#include "session/runtime.hpp"

namespace loa::ui {
namespace {

namespace attr = core::attr;
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

// omp's magic keywords: omp acts on one that stands alone in a prompt.
const QRegularExpression KEYWORDS(QStringLiteral("(?<![\\w./\\\\-])(ultrathink|chillax|orchestrate|workflowz|jevify)(?![\\w(]|\\.\\w)"));
const QRegularExpression MENTIONS(QStringLiteral("(?:^|(?<=\\s))@([^\\s,;:!?)\\]\"']+)"));
const QRegularExpression IMAGES(QStringLiteral("\\[Image #(\\d+)\\]"));

// `/command` starting the message, `@` mentions, `[Image #n]` tokens and the magic keywords.
class Highlighter final : public QSyntaxHighlighter {
  public:
    using QSyntaxHighlighter::QSyntaxHighlighter;

  protected:
    void highlightBlock(const QString& text) override {
        const auto& t = theme();
        QTextCharFormat command, mention, keyword;
        command.setForeground(t.color(Role::accent));
        command.setFontWeight(QFont::DemiBold);
        mention.setForeground(t.term(12));
        keyword.setForeground(t.term(13));
        keyword.setFontWeight(QFont::Bold);
        if (currentBlock().blockNumber() == 0 && text.startsWith(QLatin1Char('/'))) {
            const auto end = text.indexOf(QLatin1Char(' '));
            setFormat(0, end < 0 ? int(text.size()) : int(end), command);
        }
        for (auto it = MENTIONS.globalMatch(text); it.hasNext();) {
            const auto m = it.next();
            setFormat(int(m.capturedStart()), int(m.capturedLength()), mention);
        }
        for (auto it = IMAGES.globalMatch(text); it.hasNext();) {
            const auto m = it.next();
            QTextCharFormat f;
            f.setForeground(t.term(9 + m.captured(1).toInt() % 6));
            setFormat(int(m.capturedStart()), int(m.capturedLength()), f);
        }
        for (auto it = KEYWORDS.globalMatch(text); it.hasNext();) {
            const auto m = it.next();
            setFormat(int(m.capturedStart()), int(m.capturedLength()), keyword);
        }
    }
};

// Files under `folder` the ignore files keep, relative to it, breadth first and capped.
QStringList list_files(const std::filesystem::path& folder) {
    constexpr qsizetype CAP = 5000;
    QStringList out;
    std::deque<std::filesystem::path> dirs{std::filesystem::path()};
    while (!dirs.empty() && out.size() < CAP) {
        const auto rel = std::move(dirs.front());
        dirs.pop_front();
        auto entries = runtime::gitignore::list_dir(folder / rel);
        if (!entries) continue;
        for (const auto& e : *entries) {
            if (e.name == ".git") continue;
            if (e.is_dir) dirs.push_back(rel / e.name);
            else if (out.size() < CAP) out << qs((rel / e.name).generic_string());
        }
    }
    return out;
}

} // namespace

QString image_token(int n) { return QStringLiteral("[Image #%1]").arg(n); }

QString elapsed(std::int64_t ms) {
    const auto s = std::max<std::int64_t>(ms, 0) / 1000;
    if (s < 60) return QStringLiteral("%1s").arg(s);
    if (s < 3600) return QStringLiteral("%1m %2s").arg(s / 60).arg(s % 60, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1h %2m").arg(s / 3600).arg(s % 3600 / 60, 2, 10, QLatin1Char('0'));
}

std::vector<contracts::Attachment> attachments(const QString& text, const std::function<bool(const QString&)>& known,
                                               const std::vector<std::pair<int, std::filesystem::path>>& images) {
    std::vector<contracts::Attachment> out;
    const auto add = [&](std::filesystem::path path) {
        if (std::ranges::any_of(out, [&](const auto& a) { return a.path == path; })) return;
        contracts::Attachment a{path, std::nullopt};
        if (const auto mime = runtime::text::mime_of(path)) a.mime = std::string(*mime);
        out.push_back(std::move(a));
    };
    for (auto it = MENTIONS.globalMatch(text); it.hasNext();) {
        const auto path = it.next().captured(1);
        if (known(path)) add(path.toStdString());
    }
    for (const auto& [n, path] : images)
        if (text.contains(image_token(n))) add(path);
    return out;
}

Activity Activity::of(const core::Dom& dom) {
    const auto turns = dom_turns(dom);
    if (turns.empty()) return {};
    const auto* turn = turns.back();
    const auto status = turn->str_attr(attr::STATUS).and_then([](auto s) { return core::parse<core::TurnStatus>(s); });
    if (status == core::TurnStatus::Waiting) return {false, true, {}, {}};
    if (status != core::TurnStatus::Running) return {};
    Activity a{true, false, QStringLiteral("Working\u2026"), turn->int_attr(attr::STARTED)};
    for (const auto& n : dom.descendants(turn->id)) {
        if (n.kind == core::ElementKind::Call) {
            const auto s = n.str_attr(attr::STATUS).and_then([](auto v) { return core::parse<core::CallStatus>(v); });
            if (s && *s != core::CallStatus::Running && *s != core::CallStatus::Pending) continue;
            auto what = qs(n.str_attr(attr::TITLE).or_else([&] { return n.str_attr(attr::TOOL); }).value_or("Working"));
            if (what.size() > 60) what = what.left(59) + QStringLiteral("\u2026");
            a.label = what + (what.endsWith(QStringLiteral("\u2026")) ? QString() : QStringLiteral("\u2026"));
        } else if (n.kind == core::ElementKind::Message &&
                   n.str_attr(attr::STATUS).and_then([](auto v) { return core::parse<core::MessageStatus>(v); }) == core::MessageStatus::Streaming) {
            const bool thinking = n.str_attr(attr::KIND).and_then([](auto v) { return core::parse<core::MessageKind>(v); }) == core::MessageKind::Thinking;
            a.label = thinking ? QStringLiteral("Thinking\u2026") : QStringLiteral("Working\u2026");
        }
    }
    return a;
}

Composer::Composer(Workbench& wb, QWidget* parent) : QWidget(parent), wb_(wb) {
    wb.composer = this;
    setAccessibleName(QStringLiteral("composer"));
    setAcceptDrops(true);
    auto* outer = new QHBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    // The composer fills the chat column up to its max width, centered; its controls don't size it.
    auto* body = new QWidget;
    body->setMaximumWidth(theme().size(Size::composer_width));
    body->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    outer->addStretch(1);
    outer->addWidget(body, 100);
    outer->addStretch(1);
    auto* box = column(body, Size::s, Size::xs);
    indicator_ = label({}, "label", "accent");
    indicator_->hide();
    box->addWidget(indicator_);
    queued_ = new QVBoxLayout;
    box->addLayout(queued_);
    bar_ = new QHBoxLayout;
    box->addLayout(bar_);
    auto* frame = new QFrame;
    look(frame, "raised");
    auto* inner = column(frame, Size::s, Size::xs);
    // Pasted images sit inside the card, above the text that names them.
    cards_ = new QHBoxLayout;
    inner->addLayout(cards_);
    editor_ = new QPlainTextEdit;
    editor_->setAccessibleName(QStringLiteral("message"));
    editor_->setFrameShape(QFrame::NoFrame);
    editor_->setTabChangesFocus(true);
    editor_->setMaximumHeight(theme().size(Size::xl) * 10);
    editor_->installEventFilter(this);
    new Highlighter(editor_->document());
    connect(editor_, &QPlainTextEdit::textChanged, this, [this] {
        update_popup();
        send_->setEnabled(starting_ || wb_.runtime.running(shown_.value_or("")) || !text().trimmed().isEmpty());
        // A removed `[Image #n]` drops its card.
        if (std::erase_if(images_, [&](const auto& i) { return !text().contains(image_token(i.first)); }) > 0) rebuild_cards();
    });
    inner->addWidget(editor_);
    controls_ = new QHBoxLayout;
    inner->addLayout(controls_);
    box->addWidget(frame);
    popup_ = new QListWidget(this);
    popup_->setWindowFlags(Qt::ToolTip | Qt::FramelessWindowHint);
    popup_->setFocusPolicy(Qt::NoFocus);
    look(popup_, "popup");
    popup_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    popup_->setTextElideMode(Qt::ElideRight);
    popup_->setUniformItemSizes(true);
    popup_->viewport()->setAutoFillBackground(false);
    connect(popup_, &QListWidget::itemClicked, this, [this] { accept_popup(); });
    send_ = icon_button(Icon::ArrowUp, QStringLiteral("Send (Enter)"), [this] {
        if (wb_.runtime.running(shown_.value_or(""))) return wb_.runtime.interrupt();
        submit();
    });
    look(send_, "accent");
    clock_.setInterval(1000);
    connect(&clock_, &QTimer::timeout, this, &Composer::update_indicator);
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, &Composer::on_event);
    connect(&wb.runtime, &SessionRuntime::promptReturned, this, [this](const QString& t) {
        starting_ = false;
        set_text(t + (text().isEmpty() ? QString() : QStringLiteral("\n\n") + text()));
        update_indicator();
    });
    connect(&wb.runtime, &SessionRuntime::harnessesChanged, this, &Composer::rebuild_chips);
    connect(&wb.runtime, &SessionRuntime::cwdChanged, this, [this] {
        remember_folder(wb_.runtime.cwd());
        files_.clear(), files_for_.reset();
    });
    remember_folder(wb.runtime.cwd());
}

std::filesystem::path Composer::folder() const {
    const auto* s = wb_.runtime.active();
    if (auto cwd = s ? session_cwd(s->dom) : std::nullopt) return *cwd;
    return wb_.runtime.cwd();
}

void Composer::load_files() {
    const auto dir = folder();
    if (files_for_ == dir) return;
    files_for_ = dir;
    async(this, [dir] { return list_files(dir); }, [this, dir](QStringList found) {
        if (files_for_ != dir) return;
        for (const auto& f : files_)
            if (!found.contains(f)) found << f; // dropped files mentioned meanwhile
        files_ = std::move(found);
        if (editor_->hasFocus()) update_popup();
    });
}

QString Composer::text() const { return editor_->toPlainText(); }

void Composer::set_text(const QString& t) {
    editor_->setPlainText(t);
    editor_->moveCursor(QTextCursor::End);
    focus();
}

void Composer::focus() { editor_->setFocus(); }

bool Composer::open_picker(const QString& title) {
    for (auto* b : findChildren<QPushButton*>())
        if (b->accessibleName() == title && b->isVisible() && b->isEnabled()) return b->click(), true;
    return false;
}

void Composer::paintEvent(QPaintEvent*) {
    // Clear ground into 97% ground by 14% of the height, then full ground.
    const auto ground = theme().color(Role::ground);
    auto clear = ground, mostly = ground;
    clear.setAlphaF(0.0F);
    mostly.setAlphaF(ground.alphaF() * 0.97F);
    QLinearGradient fade(0, 0, 0, height());
    fade.setColorAt(0, clear);
    fade.setColorAt(0.14, mostly);
    fade.setColorAt(1, ground);
    QPainter(this).fillRect(rect(), fade);
}

void Composer::set_picker(const QString& name, PickerSpec spec) {
    pickers_.insert_or_assign(name, std::move(spec));
    rebuild_chips();
}

void Composer::remember_folder(const std::filesystem::path& folder) {
    std::erase(folders_, folder);
    folders_.insert(folders_.begin(), folder);
    if (folders_.size() > 8) folders_.resize(8);
    rebuild_chips();
}

QPushButton* Composer::chip(const PickerSpec& spec, Icon icon) {
    QString shown = spec.title;
    for (const auto& c : spec.choices)
        if (c.id == spec.current) shown = c.label;
    auto* b = button(shown, "ghost", {});
    b->setIcon(qicon(icon, Size::caption));
    b->setEnabled(!spec.choices.empty() || !spec.actions.empty());
    b->setAccessibleName(spec.title);
    b->setToolTip(spec.title);
    connect(b, &QPushButton::clicked, this, [b, spec] {
        // A chip rebuild while the menu is open deletes `b` and this slot: work on copies.
        const PickerSpec s = spec;
        const QPoint at = b->mapToGlobal(QPoint(0, 0));
        QMenu menu;
        // Unavailable choices read as muted, not as the platform's disabled look.
        menu.setStyleSheet(QStringLiteral("QMenu::item:disabled { color: %1; font-weight: normal; }").arg(theme().color(Role::text3).name(QColor::HexArgb)));
        std::vector<std::pair<QAction*, QString>> ids;
        for (const auto& c : s.choices) {
            auto* a = menu.addAction(c.detail.isEmpty() ? c.label : QStringLiteral("%1 \u00b7 %2").arg(c.label, c.detail));
            a->setCheckable(true);
            a->setChecked(c.id == s.current);
            a->setEnabled(c.enabled);
            ids.emplace_back(a, c.id);
        }
        if (!s.actions.empty() && !s.choices.empty()) menu.addSeparator();
        for (const auto& c : s.actions) ids.emplace_back(menu.addAction(c.label), c.id);
        auto* chosen = menu.exec(at - QPoint(0, menu.sizeHint().height()));
        for (const auto& [a, id] : ids)
            if (a == chosen && s.picked) s.picked(id);
    });
    return b;
}

void Composer::rebuild_chips() {
    clear(bar_);
    // The send button outlives the rebuild; `clear` would delete it.
    controls_->removeWidget(send_);
    clear(controls_);
    auto& rt = wb_.runtime;
    // Folder: the recent ones, another one, or the Files tab.
    PickerSpec folder{QStringLiteral("Folder"), {}, qs(rt.cwd().string()), {}, {}};
    for (const auto& f : folders_) folder.choices.push_back({qs(f.string()), qs(f.filename().string().empty() ? f.string() : f.filename().string()), qs(f.string())});
    folder.actions = {{QStringLiteral("browse"), QStringLiteral("Choose another folder\u2026")}, {QStringLiteral("files"), QStringLiteral("Show in Files")}};
    folder.picked = [this](const QString& id) {
        if (id == QStringLiteral("browse")) return Q_EMIT browseFolders();
        if (id == QStringLiteral("files")) return Q_EMIT showFiles();
        wb_.runtime.set_cwd(id.toStdString());
    };
    bar_->addWidget(chip(folder, Icon::Folder));
    for (const auto& [name, icon] : {std::pair{QStringLiteral("project"), Icon::Files}, std::pair{QStringLiteral("mode"), Icon::SlidersHorizontal}})
        if (auto it = pickers_.find(name); it != pickers_.end()) bar_->addWidget(chip(it->second, icon));
    bar_->addStretch(1);
    // Harnesses: the picker shows with two or more.
    PickerSpec harness{QStringLiteral("Harness"), {}, qs(rt.next_harness().value_or("")), {}, [this](const QString& id) {
                           wb_.runtime.switch_harness(id.toStdString());
                       }};
    if (const auto* s = rt.active(); s && s->harness_id()) harness.current = qs(*s->harness_id());
    for (const auto& h : rt.harnesses()) harness.choices.push_back({qs(h.id), qs(h.label), qs(h.detail.value_or("")), h.available});
    if (harness.choices.size() > 1) controls_->addWidget(chip(harness, Icon::Bot));
    for (const auto& [name, icon] : {std::pair{QStringLiteral("model"), Icon::Sparkles}, std::pair{QStringLiteral("effort"), Icon::Brain},
                                     std::pair{QStringLiteral("workflow"), Icon::GitFork}})
        if (auto it = pickers_.find(name); it != pickers_.end() && !it->second.choices.empty()) controls_->addWidget(chip(it->second, icon));
    PickerSpec access{QStringLiteral("Permissions"), {}, qs(rt.access()), {}, [this](const QString& id) { wb_.runtime.set_access(id.toStdString()); }};
    for (const auto& m : rt.access_modes()) access.choices.push_back({qs(m.id), qs(m.label), qs(m.detail)});
    if (!access.choices.empty()) controls_->addWidget(chip(access, Icon::Shield));
    controls_->addStretch(1);
    controls_->addWidget(icon_button(Icon::Plus, QStringLiteral("Mention a file (@)"), [this] { editor_->insertPlainText(QStringLiteral("@")), focus(); }));
    controls_->addWidget(send_);
}

void Composer::rebuild_cards() {
    clear(cards_);
    for (const auto& [n, path] : images_) {
        auto* card = new QLabel;
        card->setPixmap(QPixmap(qs(path.string())).scaledToHeight(theme().size(Size::xl) * 2, Qt::SmoothTransformation));
        card->setToolTip(image_token(n));
        cards_->addWidget(card);
        cards_->addWidget(icon_button(Icon::X, QStringLiteral("Remove image"), [this, n] {
            auto t = text();
            t.remove(image_token(n) + QLatin1Char(' ')).remove(image_token(n));
            set_text(t);
        }));
    }
    cards_->addStretch(1);
}

void Composer::rebuild_queue() {
    clear(queued_);
    for (std::size_t i = 0; i < queue_.size(); ++i) {
        auto* row = new QWidget;
        auto* h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        auto* l = label(queue_[i], "label", "muted");
        l->setTextFormat(Qt::PlainText);
        h->addWidget(l, 1);
        h->addWidget(icon_button(Icon::X, QStringLiteral("Remove queued message"), [this, i] {
            if (i < queue_.size()) queue_.erase(queue_.begin() + std::ptrdiff_t(i));
            rebuild_queue();
        }));
        queued_->addWidget(row);
    }
}

void Composer::attach_image(const std::filesystem::path& path) {
    int n = 1;
    for (const auto& i : images_) n = std::max(n, i.first + 1);
    images_.emplace_back(n, path);
    editor_->insertPlainText(image_token(n) + QLatin1Char(' '));
    rebuild_cards();
    focus();
}

void Composer::mention(const QString& path) {
    const auto c = editor_->textCursor();
    const bool after_word = c.position() > 0 && !text().at(c.position() - 1).isSpace();
    editor_->insertPlainText((after_word ? QStringLiteral(" @") : QStringLiteral("@")) + path + QLatin1Char(' '));
    if (!files_.contains(path)) files_.append(path);
    focus();
}

void Composer::paste_image() {
    const auto image = QGuiApplication::clipboard()->image();
    const auto dir = wb_.services.data / "pasted";
    std::filesystem::create_directories(dir);
    const auto path = dir / (std::to_string(runtime::time::now_ms()) + ".png");
    if (!image.save(qs(path.string()), "PNG")) return notify(QStringLiteral("Can't save the pasted image"));
    attach_image(path);
}

void Composer::dragEnterEvent(QDragEnterEvent* e) {
    if (e->mimeData()->hasUrls()) e->acceptProposedAction();
}

void Composer::dropEvent(QDropEvent* e) {
    static const QStringList IMAGE_TYPES{QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("gif"),
                                         QStringLiteral("webp"), QStringLiteral("bmp")};
    for (const auto& url : e->mimeData()->urls()) {
        if (!url.isLocalFile()) continue;
        const auto path = url.toLocalFile();
        if (IMAGE_TYPES.contains(QFileInfo(path).suffix().toLower())) attach_image(path.toStdString());
        else mention(path);
    }
}

// Sends now, or queues behind the running turn; a `/` command of the app runs instead.
void Composer::submit() {
    const auto message = text().trimmed();
    if (message.isEmpty()) return;
    popup_->hide();
    {
        // Clearing must not drop the images the message names before it is sent.
        const QSignalBlocker quiet(editor_);
        editor_->clear();
    }
    if (wb_.commands.slash(message)) return update_indicator();
    if (starting_ || wb_.runtime.running(shown_.value_or(""))) {
        queue_.push_back(message);
        rebuild_queue();
        return update_indicator();
    }
    send(message);
}

void Composer::send(const QString& message) {
    const auto known = [this](const QString& p) { return files_.contains(p) || QFileInfo::exists(p); };
    contracts::Prompt prompt{message.toStdString(), attachments(message, known, images_), wb_.services.node_key};
    if (queue_.empty() && text().isEmpty()) images_.clear(), rebuild_cards();
    starting_ = true;
    update_indicator();
    wb_.runtime.send(std::move(prompt));
}

void Composer::on_event(const SessionEvent& e) {
    using K = SessionEvent::Kind;
    if (e.kind == K::Activated) {
        // Each session keeps its unsent draft; a running session's queue goes back into its draft.
        auto& left = drafts_[shown_];
        left = {text(), editor_->textCursor().position(), images_, queue_};
        shown_ = e.id ? std::optional(e.id->str()) : std::nullopt;
        auto draft = std::move(drafts_[shown_]);
        drafts_.erase(shown_);
        for (const auto& q : draft.queue) draft.text = q + (draft.text.isEmpty() ? QString() : QStringLiteral("\n\n") + draft.text);
        editor_->setPlainText(draft.text);
        auto c = editor_->textCursor();
        c.setPosition(std::min(draft.cursor, int(draft.text.size())));
        editor_->setTextCursor(c);
        images_ = std::move(draft.images);
        queue_.clear();
        starting_ = false;
        rebuild_queue(), rebuild_cards(), rebuild_chips();
        if (files_for_ != folder()) files_.clear(), files_for_.reset();
    }
    if (!e.id || e.id->str() != shown_) return update_indicator();
    if (e.kind == K::Started || e.kind == K::TurnStarted) starting_ = false;
    if (e.kind == K::Busy && !wb_.runtime.running(*shown_)) {
        starting_ = false;
        // The turn ended: the next queued message goes out.
        while (!queue_.empty() && queue_.front().trimmed().isEmpty()) queue_.pop_front();
        if (!queue_.empty()) {
            auto next = queue_.front();
            queue_.pop_front();
            rebuild_queue();
            if (!wb_.commands.slash(next)) send(next);
        }
    }
    if (e.kind == K::Closed) starting_ = false;
    update_indicator();
}

void Composer::update_indicator() {
    const auto* s = wb_.runtime.active();
    const bool running = s && wb_.runtime.running(s->id.as_str());
    send_->setIcon(qicon(running ? Icon::Square : Icon::ArrowUp, Size::body, Role::on_accent));
    send_->setToolTip(running ? QStringLiteral("Stop (Esc)") : QStringLiteral("Send (Enter)"));
    send_->setEnabled(running || starting_ || !text().trimmed().isEmpty());
    editor_->setPlaceholderText(running ? QStringLiteral("Queue a message\u2026") : QStringLiteral("Ask anything, / for commands, @ for files"));
    const auto a = s ? Activity::of(s->dom) : Activity{};
    if (!starting_ && (!a.running || a.waiting)) {
        indicator_->hide();
        return clock_.stop();
    }
    QString line = starting_ && !a.running ? QStringLiteral("Starting session\u2026") : a.label;
    if (a.running) {
        const auto since = a.started ? elapsed(runtime::time::now_ms() - *a.started) + QStringLiteral(" \u00b7 ") : QString();
        line += QStringLiteral("  %1esc to interrupt").arg(since);
    }
    indicator_->setText(line);
    indicator_->show();
    if (!clock_.isActive()) clock_.start();
}

void Composer::update_popup() {
    const auto c = editor_->textCursor();
    const auto t = text();
    int at = int(c.position()) - 1;
    while (at >= 0 && !t[at].isSpace() && t[at] != QLatin1Char('@') && t[at] != QLatin1Char('/')) --at;
    const bool slash = at == 0 && t.startsWith(QLatin1Char('/'));
    const bool mention = at >= 0 && t[at] == QLatin1Char('@') && (at == 0 || t[at - 1].isSpace());
    if (!slash && !mention) {
        dismissed_ = false;
        return popup_->hide();
    }
    if (at != trigger_at_) dismissed_ = false;
    trigger_at_ = at;
    trigger_ = t[at];
    if (dismissed_) return;
    if (mention) load_files();
    const auto word = t.mid(at + 1, c.position() - at - 1);
    QStringList items, details;
    if (slash) {
        auto rows = wb_.commands.slash_rows();
        rows.insert(rows.end(), harness_commands_.begin(), harness_commands_.end());
        for (const auto& [name, help] : rows) items << name, details << help;
    } else {
        items = files_;
    }
    popup_->clear();
    // As wide as the composer, so descriptions have room; the command in text, its description muted.
    const auto* body = editor_->parentWidget()->parentWidget();
    const auto muted = theme().color(Role::text2).name();
    const int pad = theme().size(Size::s);
    for (const int i : fuzzy_filter(word, items, 50)) {
        auto* item = new QListWidgetItem(popup_);
        item->setData(Qt::UserRole, items[i]);
        auto* row = new QLabel(slash ? QStringLiteral("/%1&nbsp;&nbsp;<span style='color:%2'>%3</span>")
                                           .arg(items[i].toHtmlEscaped(), muted,
                                                popup_->fontMetrics().elidedText(details[i], Qt::ElideRight, body->width() / 2).toHtmlEscaped())
                                     : items[i].toHtmlEscaped());
        row->setTextFormat(Qt::RichText);
        row->setContentsMargins(pad, pad / 2, pad, pad / 2);
        item->setSizeHint(row->sizeHint());
        popup_->setItemWidget(item, row);
    }
    if (popup_->count() == 0) return popup_->hide();
    popup_->setCurrentRow(0);
    const int rows = std::min(popup_->count(), 8);
    popup_->resize(body->width(), popup_->sizeHintForRow(0) * rows + 2 * popup_->frameWidth() + pad);
    // Above the whole composer, so the chip row and the card stay visible.
    popup_->move(body->mapToGlobal(QPoint(0, -popup_->height() - pad / 2)));
    popup_->show();
}

void Composer::accept_popup() {
    auto* item = popup_->currentItem();
    if (!item || trigger_at_ < 0) return;
    auto c = editor_->textCursor();
    c.setPosition(trigger_at_);
    c.setPosition(editor_->textCursor().position(), QTextCursor::KeepAnchor);
    c.insertText(trigger_ + item->data(Qt::UserRole).toString() + QLatin1Char(' '));
    popup_->hide();
}

bool Composer::eventFilter(QObject* watched, QEvent* event) {
    // The editor is filtered from construction on, before the popup exists.
    if (watched != editor_ || !popup_) return QWidget::eventFilter(watched, event);
    // The popup is its own window: it goes when the editor loses focus or leaves the screen.
    if (event->type() == QEvent::FocusOut || event->type() == QEvent::Hide) popup_->hide();
    const bool popup = popup_->isVisible();
    // A window-level Escape shortcut must not swallow the key that closes the popup.
    if (event->type() == QEvent::ShortcutOverride && popup && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    if (event->type() != QEvent::KeyPress) return QWidget::eventFilter(watched, event);
    const auto* k = static_cast<QKeyEvent*>(event);
    if (popup && (k->key() == Qt::Key_Up || k->key() == Qt::Key_Down)) {
        const int row = popup_->currentRow() + (k->key() == Qt::Key_Down ? 1 : -1);
        popup_->setCurrentRow(std::clamp(row, 0, popup_->count() - 1));
        return true;
    }
    if (popup && (k->key() == Qt::Key_Tab || ((k->key() == Qt::Key_Return || k->key() == Qt::Key_Enter) && !k->modifiers()))) {
        accept_popup();
        return true;
    }
    if (popup && k->key() == Qt::Key_Escape) {
        dismissed_ = true;
        popup_->hide();
        return true;
    }
    if ((k->key() == Qt::Key_Return || k->key() == Qt::Key_Enter) && !(k->modifiers() & Qt::ShiftModifier)) {
        submit();
        return true;
    }
    if (k->matches(QKeySequence::Paste) && QGuiApplication::clipboard()->mimeData()->hasImage()) {
        paste_image();
        return true;
    }
    return false;
}

} // namespace loa::ui
