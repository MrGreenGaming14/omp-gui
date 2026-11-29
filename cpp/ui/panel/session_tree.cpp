#include "panel/session_tree.hpp"

#include <set>

#include <QMenu>
#include <QTreeWidget>
#include <QVBoxLayout>

#include "kit/widgets.hpp"
#include "loa/contracts/session.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/value.hpp"

namespace loa::ui {
namespace {

namespace attr = core::attr;
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

TreeSession links_of(const std::string& id, const core::Dom& dom) {
    TreeSession s{id, {}, {}, {}, {}};
    if (const auto* root = dom.root()) {
        if (auto p = root->str_attr(attr::PARENT_SESSION)) s.parent = std::string(*p);
        if (auto seq = root->int_attr(attr::FORKED_AT); seq && *seq >= 0) s.forked_at = std::uint64_t(*seq);
    }
    if (auto summary = contracts::SessionSummary::from_dom(dom, false)) s.title = summary->title;
    return s;
}

} // namespace

std::string first_line(const core::Dom& dom, core::NodeId turn) {
    for (const auto* m : dom.children_of_kind(turn, core::ElementKind::Message)) {
        if (m->str_attr(attr::ROLE) != "user") continue;
        for (const auto& line : qs(m->text).split(QLatin1Char('\n')))
            if (!line.trimmed().isEmpty()) return line.trimmed().toStdString();
        return {};
    }
    return {};
}

std::vector<TreeSession> family(const std::map<std::string, TreeSession>& links, const std::string& current) {
    // The family's root: the oldest ancestor still stored.
    std::string top = current;
    std::set<std::string> seen{top};
    for (auto it = links.find(top); it != links.end() && it->second.parent && links.contains(*it->second.parent) &&
                                    seen.insert(*it->second.parent).second;
         it = links.find(top))
        top = *it->second.parent;
    std::vector<TreeSession> out;
    std::vector<std::string> queue{top};
    std::set<std::string> visited;
    while (!queue.empty()) {
        auto id = queue.back();
        queue.pop_back();
        if (!visited.insert(id).second || !links.contains(id)) continue;
        out.push_back(links.at(id));
        for (const auto& [child, s] : links)
            if (s.parent == id) queue.push_back(child);
    }
    return out;
}

std::vector<TreeSession> read_family(const session::Library& library, const std::string& current) {
    std::map<std::string, TreeSession> links;
    if (auto listings = library.store().list())
        for (const auto& listing : *listings)
            if (const auto* info = std::get_if<bus::SessionInfo>(&listing))
                if (auto dom = library.load(info->id)) links.emplace(info->id, links_of(info->id, *dom));
    auto out = family(links, current);
    // Turns of the current session and every session something forked from.
    std::set<std::string> parents{current};
    for (const auto& s : out)
        if (s.parent) parents.insert(*s.parent);
    for (auto& s : out) {
        if (!parents.contains(s.id)) continue;
        auto dom = library.load(s.id);
        for (const auto& [node, seq] : library.turn_seqs(s.id).value_or(std::vector<std::pair<core::NodeId, std::uint64_t>>{}))
            s.turns.emplace_back(node, seq, dom ? first_line(*dom, node) : std::string());
    }
    return out;
}

SessionTree::SessionTree(QWidget* parent) : QWidget(parent) {
    setAccessibleName(QStringLiteral("session tree"));
    auto* box = new QVBoxLayout(this);
    box->setContentsMargins(0, 0, 0, 0);
    tree_ = new QTreeWidget;
    tree_->setHeaderHidden(true);
    tree_->setFrameShape(QFrame::NoFrame);
    tree_->setContextMenuPolicy(Qt::CustomContextMenu);
    box->addWidget(tree_);
    const auto at = [this](QTreeWidgetItem* item) {
        return std::pair{item->data(0, Qt::UserRole).toString(), core::NodeId{item->data(0, Qt::UserRole + 1).toULongLong()}};
    };
    connect(tree_, &QTreeWidget::itemActivated, this, [this, at](QTreeWidgetItem* item) {
        if (auto [s, turn] = at(item); turn.value == 0) Q_EMIT open(s);
    });
    connect(tree_, &QWidget::customContextMenuRequested, this, [this, at](const QPoint& p) {
        auto* item = tree_->itemAt(p);
        if (!item) return;
        const auto [s, turn] = at(item);
        QMenu menu(this);
        menu.addAction(QStringLiteral("Open"), [this, s] { Q_EMIT open(s); });
        if (turn.value != 0) {
            menu.addAction(QStringLiteral("Fork here"), [this, s, turn] { Q_EMIT fork(s, turn); });
            menu.addAction(QStringLiteral("Rewind here"), [this, s, turn] { Q_EMIT rewind(s, turn); });
        }
        menu.exec(tree_->viewport()->mapToGlobal(p));
    });
}

void SessionTree::show_family(const std::vector<TreeSession>& fam, const std::string& current) {
    tree_->clear();
    std::map<std::string, QTreeWidgetItem*> items;
    for (const auto& s : fam) {
        // A fork sits under its parent's turn that started at or before its fork point.
        QTreeWidgetItem* parent = nullptr;
        if (s.parent && items.contains(*s.parent)) {
            parent = items.at(*s.parent);
            for (int i = 0; i < parent->childCount(); ++i)
                if (parent->child(i)->data(0, Qt::UserRole + 2).toULongLong() <= s.forked_at.value_or(0)) parent = parent->child(i);
                else break;
        }
        auto* item = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(tree_);
        item->setText(0, (s.id == current ? QStringLiteral("\u25cf ") : QString()) + qs(s.title.empty() ? s.id : s.title));
        item->setData(0, Qt::UserRole, qs(s.id));
        items.emplace(s.id, item);
        for (const auto& [node, seq, line] : s.turns) {
            auto* turn = new QTreeWidgetItem(item);
            turn->setText(0, qs(line.empty() ? "(turn)" : line));
            turn->setData(0, Qt::UserRole, qs(s.id));
            turn->setData(0, Qt::UserRole + 1, quint64(node.value));
            turn->setData(0, Qt::UserRole + 2, quint64(seq));
        }
    }
    tree_->expandAll();
}

} // namespace loa::ui
