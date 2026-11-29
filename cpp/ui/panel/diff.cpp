#include "panel/diff.hpp"

#include <charconv>

#include <QDesktopServices>
#include <QHBoxLayout>
#include <QListWidget>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QUrl>

#include "core/async.hpp"
#include "kit/widgets.hpp"
#include "loa/runtime/diff.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/proc.hpp"

namespace loa::ui {
namespace {

using Tag = DiffLine::Tag;
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

std::optional<std::uint32_t> number(std::string_view s) {
    std::uint32_t v = 0;
    if (s.starts_with('+')) s.remove_prefix(1);
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return ec == std::errc{} && p == s.data() + s.size() && !s.empty() ? std::optional(v) : std::nullopt;
}

// `-a[,b] +c[,d] @@`: the starting line numbers and lengths.
std::optional<std::array<std::uint32_t, 4>> hunk_header(std::string_view rest) {
    std::array<std::uint32_t, 4> out{};
    const auto at = rest.find("@@");
    if (at == std::string_view::npos) return std::nullopt;
    auto ranges = qs(rest.substr(0, at)).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (ranges.size() != 2 || !ranges[0].startsWith(QLatin1Char('-')) || !ranges[1].startsWith(QLatin1Char('+'))) return std::nullopt;
    for (int side = 0; side < 2; ++side) {
        const auto parts = ranges[side].mid(1).split(QLatin1Char(','));
        const auto start = number(parts[0].toStdString());
        const auto len = parts.size() > 1 ? number(parts[1].toStdString()) : std::optional<std::uint32_t>(1);
        if (!start || !len) return std::nullopt;
        out[std::size_t(side * 2)] = *start, out[std::size_t(side * 2 + 1)] = *len;
    }
    return out;
}

std::string strip_path(std::string_view p) {
    p = p.substr(0, p.find('\t'));
    if (p == "/dev/null") return {};
    if (p.starts_with("a/") || p.starts_with("b/")) p.remove_prefix(2);
    return std::string(p);
}

// Emphasis on the words that differ between a run of deleted lines and the inserted lines after it.
void emphasize(std::vector<DiffLine>& lines, std::size_t del_begin, std::size_t ins_begin, std::size_t end) {
    for (std::size_t i = 0; del_begin + i < ins_begin && ins_begin + i < end; ++i) {
        auto& a = lines[del_begin + i];
        auto& b = lines[ins_begin + i];
        const auto d = runtime::diff::diff_words(a.text, b.text);
        if (d.ratio() < 0.5F) continue;
        const auto at = [](const std::vector<std::string_view>& toks, const std::string& text, std::size_t i, std::size_t n) {
            if (n == 0 || i >= toks.size()) return std::pair<std::size_t, std::size_t>{0, 0};
            const auto begin = std::size_t(toks[i].data() - text.data());
            const auto& last = toks[i + n - 1];
            return std::pair{begin, std::size_t(last.data() - text.data()) + last.size()};
        };
        for (const auto& op : d.ops) {
            if (op.tag == runtime::diff::Tag::equal) continue;
            if (op.old_len) a.emphasis.push_back(at(d.old_tokens, a.text, op.old_index, op.old_len));
            if (op.new_len) b.emphasis.push_back(at(d.new_tokens, b.text, op.new_index, op.new_len));
        }
    }
}

void finish_runs(FileDiff& f) {
    for (std::size_t i = 0; i < f.lines.size();) {
        if (f.lines[i].tag != Tag::Delete) {
            ++i;
            continue;
        }
        const auto del = i;
        while (i < f.lines.size() && f.lines[i].tag == Tag::Delete) ++i;
        const auto ins = i;
        while (i < f.lines.size() && f.lines[i].tag == Tag::Insert) ++i;
        emphasize(f.lines, del, ins, i);
    }
}

} // namespace

std::size_t FileDiff::count(Tag tag) const {
    return std::size_t(std::ranges::count_if(lines, [tag](const DiffLine& l) { return l.tag == tag; }));
}

Result<std::vector<FileDiff>> parse_unified(std::string_view input) {
    std::vector<FileDiff> files;
    std::uint32_t old_left = 0, new_left = 0, old_no = 0, new_no = 0;
    std::size_t line_no = 0;
    bool git = false;
    const auto start = [&] {
        if (!files.empty()) finish_runs(files.back());
        files.emplace_back();
    };
    for (const auto& line : qs(input).split(QLatin1Char('\n'))) {
        ++line_no;
        const auto text = line.toStdString();
        std::string_view l = text;
        if (old_left > 0 || new_left > 0) {
            const char c = l.empty() ? ' ' : l[0];
            const auto body = l.empty() ? std::string_view{} : l.substr(1);
            if (c == '\\') continue;
            if (c == ' ' && old_left && new_left) files.back().lines.push_back({Tag::Equal, old_no++, new_no++, std::string(body), {}}), --old_left, --new_left;
            else if (c == '-' && old_left) files.back().lines.push_back({Tag::Delete, old_no++, std::nullopt, std::string(body), {}}), --old_left;
            else if (c == '+' && new_left) files.back().lines.push_back({Tag::Insert, std::nullopt, new_no++, std::string(body), {}}), --new_left;
            else return fail(Errc::parse, std::format("line {}: the hunk ended early", line_no));
            continue;
        }
        if (l.starts_with("diff --git ")) {
            start();
            git = true;
            const auto b = l.rfind(" b/");
            files.back().old_path = strip_path(l.substr(11, b == std::string_view::npos ? l.size() : b - 11));
            if (b != std::string_view::npos) files.back().new_path = strip_path(l.substr(b + 1));
        } else if (l.starts_with("--- ")) {
            if (!git || files.empty()) start();
            files.back().old_path = strip_path(l.substr(4));
        } else if (l.starts_with("+++ ") && !files.empty()) {
            files.back().new_path = strip_path(l.substr(4));
            git = false;
        } else if (l.starts_with("Binary files") && !files.empty()) {
            files.back().binary = true;
        } else if (l.starts_with("new file") && !files.empty()) {
            files.back().old_path.clear();
        } else if (l.starts_with("deleted file") && !files.empty()) {
            files.back().new_path.clear();
        } else if (l.starts_with("@@")) {
            const auto h = hunk_header(l.substr(2));
            if (!h) return fail(Errc::parse, std::format("line {}: bad hunk header", line_no));
            if (files.empty()) return fail(Errc::parse, std::format("line {}: a hunk outside any file", line_no));
            const auto at = l.find("@@", 2);
            files.back().lines.push_back({Tag::Hunk, std::nullopt, std::nullopt, std::string(at == std::string_view::npos ? "" : l.substr(at + 2)), {}});
            old_no = (*h)[0], old_left = (*h)[1], new_no = (*h)[2], new_left = (*h)[3];
            if (old_left == 0 && old_no == 0) old_no = 1;
        }
    }
    if (old_left > 0 || new_left > 0) return fail(Errc::parse, std::format("line {}: the diff ends inside a hunk", line_no));
    if (!files.empty()) finish_runs(files.back());
    return files;
}

std::vector<DiffRow> diff_rows(const FileDiff& file, bool split, const std::set<std::size_t>& open) {
    std::vector<DiffRow> rows;
    const auto& lines = file.lines;
    for (std::size_t i = 0; i < lines.size();) {
        if (lines[i].tag == Tag::Equal) {
            auto end = i;
            while (end < lines.size() && lines[end].tag == Tag::Equal) ++end;
            const bool edge = i == 0 || lines[i - 1].tag == Tag::Hunk;
            const bool tail = end == lines.size() || lines[end].tag == Tag::Hunk;
            const std::size_t head = edge ? 0 : CONTEXT, keep = tail ? 0 : CONTEXT;
            const bool folds = end - i > head + keep + 1 && !open.contains(i);
            for (auto k = i; k < end; ++k) {
                if (folds && k == i + head) {
                    rows.push_back({std::nullopt, std::nullopt, i, end - i - head - keep});
                    k = end - keep - 1;
                    continue;
                }
                rows.push_back({k, k});
            }
            i = end;
        } else if (!split || lines[i].tag == Tag::Hunk) {
            rows.push_back({i, i});
            ++i;
        } else {
            // A change run pairs its deleted and inserted lines side by side.
            auto del_end = i;
            while (del_end < lines.size() && lines[del_end].tag == Tag::Delete) ++del_end;
            auto ins_end = del_end;
            while (ins_end < lines.size() && lines[ins_end].tag == Tag::Insert) ++ins_end;
            for (std::size_t k = 0; k < std::max(del_end - i, ins_end - del_end); ++k)
                rows.push_back({i + k < del_end ? std::optional(i + k) : std::nullopt,
                                del_end + k < ins_end ? std::optional(del_end + k) : std::nullopt});
            i = ins_end;
        }
    }
    return rows;
}

DiffPane::DiffPane(QWidget* parent) : QWidget(parent) {
    setAccessibleName(QStringLiteral("diff"));
    auto* box = column(this, Size::xs, Size::xs);
    list_ = new QListWidget;
    list_->setMaximumHeight(theme().size(Size::xl) * 6);
    connect(list_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row >= 0 && std::size_t(row) != selected_) selected_ = std::size_t(row), open_.clear(), rebuild();
    });
    box->addWidget(list_);
    body_ = new QWidget;
    column(body_, Size::xs, Size::xs)->setContentsMargins(0, 0, 0, 0);
    box->addWidget(body_, 1);
    show_diff(std::vector<FileDiff>{});
}

void DiffPane::refresh(const std::filesystem::path& dir) {
    note_ = QStringLiteral("Reading changes\u2026");
    async(this, [dir]() -> Result<runtime::ProcOutput> {
        auto out = runtime::run({.program = "git", .args = {"diff", "--no-color", "--no-ext-diff", "HEAD"}, .cwd = dir});
        if (!out || !out->status.ok()) return out;
        // Untracked files show as added ones.
        auto others = runtime::run({.program = "git", .args = {"ls-files", "--others", "--exclude-standard", "-z"}, .cwd = dir});
        if (!others || !others->status.ok()) return out;
        for (std::size_t at = 0; at < others->out.size();) {
            auto end = others->out.find('\0', at);
            if (end == std::string::npos) end = others->out.size();
            if (auto added = runtime::run({.program = "git", .args = {"diff", "--no-color", "--no-ext-diff", "--no-index", "--", "/dev/null", others->out.substr(at, end - at)}, .cwd = dir}))
                out->out += added->out;
            at = end + 1;
        }
        return out;
    }, [this](Result<runtime::ProcOutput> out) {
        if (!out || !out->status.ok()) return note_ = QStringLiteral("Not a git repository with commits"), files_.clear(), rebuild();
        show_diff(parse_unified(out->out));
    });
}

void DiffPane::show_diff(Result<std::vector<FileDiff>> files) {
    note_ = files ? QStringLiteral("No changes") : QStringLiteral("Can't read the diff: %1").arg(QString::fromStdString(files.error().msg));
    files_ = files ? std::move(*files) : std::vector<FileDiff>{};
    selected_ = 0;
    open_.clear();
    list_->blockSignals(true);
    list_->clear();
    for (const auto& f : files_)
        list_->addItem(QStringLiteral("%1  +%2 -%3").arg(qs(f.path())).arg(f.count(Tag::Insert)).arg(f.count(Tag::Delete)));
    list_->setCurrentRow(0);
    list_->blockSignals(false);
    list_->setVisible(files_.size() > 1);
    rebuild();
}

void DiffPane::rebuild() {
    auto* box = static_cast<QVBoxLayout*>(body_->layout());
    clear(box);
    if (files_.empty()) return box->addWidget(empty_state(empty_icon_, note_, empty_hint_)), void();
    const auto& f = files_[selected_];
    auto* bar = new QHBoxLayout;
    bar->addWidget(button(qs(f.path()), "row", [this, p = f.path()] { Q_EMIT openFile(qs(p)); }), 1);
    bar->addWidget(button(split_ ? QStringLiteral("Unified") : QStringLiteral("Split"), "ghost", [this] { split_ = !split_, rebuild(); }));
    box->addLayout(bar);
    if (f.binary) return box->addWidget(label(QStringLiteral("Binary file"), "label", "muted")), void();
    const auto& t = theme();
    const auto cell = [&](std::optional<std::size_t> i, bool old_side) {
        if (!i) return QStringLiteral("<td></td><td></td>");
        const auto& l = f.lines[*i];
        if (l.tag == Tag::Hunk) return QStringLiteral("<td></td><td style='color:%1'>@@%2</td>").arg(t.color(Role::text3).name(), qs(l.text).toHtmlEscaped());
        const auto no = old_side ? l.old_no : l.new_no;
        const auto bg = l.tag == Tag::Delete ? t.color(Role::removed_bg) : l.tag == Tag::Insert ? t.color(Role::added_bg) : QColor(Qt::transparent);
        const auto strong = t.color(l.tag == Tag::Insert ? Role::ok : Role::danger);
        QString text;
        std::size_t at = 0;
        for (const auto& [b, e] : l.emphasis) {
            text += qs(std::string_view(l.text).substr(at, b - at)).toHtmlEscaped();
            text += QStringLiteral("<span style='color:%1;font-weight:600'>%2</span>").arg(strong.name(), qs(std::string_view(l.text).substr(b, e - b)).toHtmlEscaped());
            at = e;
        }
        text += qs(std::string_view(l.text).substr(std::min(at, l.text.size()))).toHtmlEscaped();
        const QChar sign = l.tag == Tag::Delete ? QLatin1Char('-') : l.tag == Tag::Insert ? QLatin1Char('+') : QLatin1Char(' ');
        return QStringLiteral("<td style='color:%1'>%2</td><td style='background:%3'>%4%5</td>")
            .arg(t.color(Role::text3).name(), no ? QString::number(*no) : QString(), bg.name(QColor::HexArgb), sign, text);
    };
    QString html = QStringLiteral("<table cellspacing='0' cellpadding='1' style='font-family:monospace; white-space:pre'>");
    for (const auto& r : diff_rows(f, split_, open_)) {
        if (r.hidden) {
            html += QStringLiteral("<tr><td></td><td><a href='fold:%1'>\u2026 %2 unchanged lines</a></td></tr>").arg(r.fold).arg(r.hidden);
            continue;
        }
        const bool deleted = r.left && f.lines[*r.left].tag == Tag::Delete;
        html += QStringLiteral("<tr>") + (split_ ? cell(r.left, true) + cell(r.right, false) : cell(r.left, deleted || !r.left)) + QStringLiteral("</tr>");
    }
    auto* text = label(html + QStringLiteral("</table>"), "mono");
    text->setTextFormat(Qt::RichText);
    text->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    connect(text, &QLabel::linkActivated, this, [this](const QString& link) {
        open_.insert(link.mid(5).toULongLong());
        rebuild();
    });
    box->addWidget(scroller(text), 1);
}

FilesPane::FilesPane(QWidget* parent) : QWidget(parent) {
    setAccessibleName(QStringLiteral("files"));
    auto* box = new QVBoxLayout(this);
    box->setContentsMargins(0, 0, 0, 0);
    tree_ = new QTreeWidget;
    tree_->setHeaderHidden(true);
    tree_->setFrameShape(QFrame::NoFrame);
    box->addWidget(tree_);
    connect(tree_, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem* item) { load(item); });
    // Double-click (or Enter) opens a file with the system's opener.
    connect(tree_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        if (item->childIndicatorPolicy() != QTreeWidgetItem::ShowIndicator)
            QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString((root_ / item->data(0, Qt::UserRole).toString().toStdString()).string())));
    });
}

void FilesPane::set_root(const std::filesystem::path& root) {
    root_ = root;
    tree_->clear();
    load(tree_->invisibleRootItem());
}

// Lists a directory's children on first expansion; directories get a lazy indicator.
void FilesPane::load(QTreeWidgetItem* dir) {
    const auto rel = dir->data(0, Qt::UserRole).toString().toStdString();
    if (dir->data(0, Qt::UserRole + 1).toBool()) return;
    dir->setData(0, Qt::UserRole + 1, true);
    auto listed = runtime::gitignore::list_dir(root_ / rel);
    if (!listed) {
        auto* e = new QTreeWidgetItem(dir, {QString::fromStdString(listed.error().msg)});
        e->setForeground(0, theme().color(Role::danger));
        return;
    }
    std::ranges::stable_sort(*listed, [](const auto& a, const auto& b) { return a.is_dir != b.is_dir ? a.is_dir : a.name < b.name; });
    for (const auto& entry : *listed) {
        auto* item = new QTreeWidgetItem(dir, {qs(entry.name)});
        item->setData(0, Qt::UserRole, qs(rel.empty() ? entry.name : rel + "/" + entry.name));
        item->setIcon(0, qicon(entry.is_dir ? Icon::Folder : Icon::FileText, Size::caption));
        if (entry.is_dir) item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
    }
}

void FilesPane::refresh() {
    std::set<QString> expanded;
    for (QTreeWidgetItemIterator it(tree_); *it; ++it)
        if ((*it)->isExpanded()) expanded.insert((*it)->data(0, Qt::UserRole).toString());
    set_root(root_);
    for (bool more = true; more;) {
        more = false;
        for (QTreeWidgetItemIterator it(tree_); *it; ++it)
            if (expanded.contains((*it)->data(0, Qt::UserRole).toString()) && !(*it)->isExpanded()) (*it)->setExpanded(true), more = true;
    }
}

QStringList FilesPane::visible() const {
    QStringList out;
    for (QTreeWidgetItemIterator it(tree_); *it; ++it)
        if ((*it)->childIndicatorPolicy() != QTreeWidgetItem::ShowIndicator && !(*it)->data(0, Qt::UserRole).toString().isEmpty())
            out << (*it)->data(0, Qt::UserRole).toString();
    return out;
}

} // namespace loa::ui
