#include "core/commands.hpp"

#include <QKeyEvent>
#include <QLineEdit>
#include <QHBoxLayout>
#include <QListWidget>
#include <QShortcut>
#include <QVBoxLayout>

#include "core/workbench.hpp"
#include "kit/text.hpp"
#include "kit/widgets.hpp"

namespace loa::ui {

void CommandTable::add(Command command) { commands_.push_back(std::move(command)); }

std::vector<Command> CommandTable::list() const {
    std::vector<Command> out;
    for (const auto& c : commands_) {
        if (c.when && !c.when()) continue;
        if (c.each) {
            for (auto& member : c.each()) out.push_back(std::move(member));
        } else if (!c.title.isEmpty()) {
            out.push_back(c);
        }
    }
    return out;
}

bool CommandTable::run(const QString& id, const QString& args) const {
    for (const auto& c : commands_) {
        if (c.when && !c.when()) continue;
        if (c.id == id && c.run) return c.run(args), true;
        if (c.each)
            for (const auto& member : c.each())
                if (member.id == id && member.run) return member.run(args), true;
    }
    return false;
}

bool CommandTable::slash(const QString& text) const {
    if (!text.startsWith(QLatin1Char('/'))) return false;
    const auto space = text.indexOf(QLatin1Char(' '));
    const QString name = text.mid(1, space < 0 ? -1 : space - 1);
    const QString args = space < 0 ? QString() : text.mid(space + 1).trimmed();
    for (const auto& c : commands_)
        if (c.slash == name && c.run && (!c.when || c.when())) return c.run(args), true;
    return false;
}

std::vector<std::pair<QString, QString>> CommandTable::slash_rows() const {
    std::vector<std::pair<QString, QString>> out;
    for (const auto& c : commands_)
        if (!c.slash.isEmpty()) out.emplace_back(c.slash, c.help);
    return out;
}

void CommandTable::install(QWidget* window) const {
    for (const auto& c : commands_) {
        if (c.keys.isEmpty() || !c.run) continue;
        auto* s = new QShortcut(c.keys, window);
        s->setContext(Qt::WindowShortcut);
        QObject::connect(s, &QShortcut::activated, window, [this, id = c.id] {
            if (!run(id)) notify(QStringLiteral("%1 isn't available now").arg(id));
        });
    }
}

Palette::Palette(const CommandTable& table, QWidget* parent) : QFrame(parent), table_(table) {
    setAccessibleName(QStringLiteral("command palette"));
    look(this, "popup");
    setWindowFlags(Qt::Popup | Qt::FramelessWindowHint);
    auto* box = column(this, Size::s, Size::xs);
    filter_ = new QLineEdit;
    filter_->setPlaceholderText(QStringLiteral("Type a command"));
    filter_->installEventFilter(this);
    box->addWidget(filter_);
    list_ = new QListWidget;
    list_->setFrameShape(QFrame::NoFrame);
    box->addWidget(list_);
    connect(filter_, &QLineEdit::textChanged, this, &Palette::refill);
    connect(list_, &QListWidget::itemActivated, this, &Palette::run_current);
    resize(theme().size(Size::popup_width), theme().size(Size::detach_height));
}

void Palette::open(bool shortcuts) {
    shortcuts_ = shortcuts;
    filter_->clear();
    refill();
    if (auto* w = parentWidget()) {
        const QPoint top = w->mapToGlobal(QPoint((w->width() - width()) / 2, theme().size(Size::topbar)));
        move(top);
    }
    show();
    filter_->setFocus();
}

void Palette::toggle() {
    if (isVisible()) hide();
    else open();
}

void Palette::refill() {
    list_->clear();
    shown_.clear();
    auto all = table_.list();
    if (shortcuts_) std::erase_if(all, [](const Command& c) { return c.keys.isEmpty(); });
    QStringList titles;
    for (const auto& c : all) titles << c.title;
    for (const int i : fuzzy_filter(filter_->text(), titles, 200)) shown_.push_back(all[std::size_t(i)]);
    for (const auto& c : shown_) {
        // Title left, keys right-aligned in their own column.
        auto* item = new QListWidgetItem(list_);
        item->setData(Qt::AccessibleTextRole, c.title);
        item->setToolTip(c.section);
        auto* row = new QWidget;
        row->setAttribute(Qt::WA_TransparentForMouseEvents);
        auto* h = new QHBoxLayout(row);
        h->setContentsMargins(theme().size(Size::xs), 0, theme().size(Size::xs), 0);
        h->addWidget(label(c.title, "label"), 1);
        if (const auto keys = c.keys.toString(QKeySequence::NativeText); !keys.isEmpty()) h->addWidget(label(keys, "caption", "faint"));
        item->setSizeHint(row->sizeHint());
        list_->setItemWidget(item, row);
    }
    list_->setCurrentRow(0);
    // The popup fits its rows exactly, up to a dozen; the list scrolls past that.
    int height = 0;
    for (int i = 0; i < std::min(list_->count(), 12); ++i) height += list_->sizeHintForRow(i);
    list_->setVisible(list_->count() > 0);
    list_->setFixedHeight(height + 2 * list_->frameWidth());
    resize(width(), sizeHint().height());
}

void Palette::run_current() {
    const int row = list_->currentRow();
    if (row < 0 || row >= int(shown_.size())) return;
    const auto id = shown_[std::size_t(row)].id;
    hide();
    table_.run(id);
}

bool Palette::eventFilter(QObject* watched, QEvent* event) {
    if (watched == filter_ && event->type() == QEvent::KeyPress) {
        const auto key = static_cast<QKeyEvent*>(event)->key();
        if (key == Qt::Key_Down || key == Qt::Key_Up) {
            const int row = std::clamp(list_->currentRow() + (key == Qt::Key_Down ? 1 : -1), 0, std::max(0, list_->count() - 1));
            list_->setCurrentRow(row);
            return true;
        }
        if (key == Qt::Key_Return || key == Qt::Key_Enter) return run_current(), true;
    }
    return QFrame::eventFilter(watched, event);
}

} // namespace loa::ui
