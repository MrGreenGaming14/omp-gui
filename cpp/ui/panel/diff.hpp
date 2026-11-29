#pragma once

// The Changes tab (the working tree's `git diff HEAD` plus untracked files, in unified or split view, long unchanged runs
// folded, changed words emphasized) and the Files tab (a lazy, gitignore-aware tree of the folder).

#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <QWidget>

#include "kit/icons.hpp"
#include "loa/runtime/error.hpp"

class QListWidget;
class QTreeWidget;
class QTreeWidgetItem;
class QLabel;

namespace loa::ui {

struct DiffLine {
    enum class Tag : std::uint8_t { Equal, Delete, Insert, Hunk } tag = Tag::Equal;
    std::optional<std::uint32_t> old_no, new_no;
    std::string text;
    // Changed words, as byte ranges of `text`.
    std::vector<std::pair<std::size_t, std::size_t>> emphasis;
};

struct FileDiff {
    std::string old_path, new_path; // empty for an added or deleted side
    bool binary = false;
    std::vector<DiffLine> lines;
    [[nodiscard]] std::string path() const { return new_path.empty() ? old_path : new_path; }
    [[nodiscard]] std::size_t count(DiffLine::Tag tag) const;
};

// One `FileDiff` per file of a plain (`diff -u`) or git style diff; text before the first file is
// skipped. The error names the 1-based input line.
[[nodiscard]] Result<std::vector<FileDiff>> parse_unified(std::string_view input);

// A display row: a line index, a split pair, or a fold hiding `hidden` unchanged lines at `fold`.
struct DiffRow {
    std::optional<std::size_t> left, right;
    std::size_t fold = 0, hidden = 0;
};
// Unchanged runs longer than 2·CONTEXT+1 fold to their first and last CONTEXT lines unless `open`.
inline constexpr std::size_t CONTEXT = 3;
[[nodiscard]] std::vector<DiffRow> diff_rows(const FileDiff& file, bool split, const std::set<std::size_t>& open);

class DiffPane : public QWidget {
    Q_OBJECT
  public:
    explicit DiffPane(QWidget* parent = nullptr);
    // Reads `git diff HEAD` in `dir` off the GUI thread.
    void refresh(const std::filesystem::path& dir);
    void show_diff(Result<std::vector<FileDiff>> files);
    // The empty state's icon and hint, for hosts other than the Changes tab.
    void set_empty(Icon icon, QString hint) { empty_icon_ = icon, empty_hint_ = std::move(hint), rebuild(); }

  Q_SIGNALS:
    void openFile(const QString& path);

  private:
    void rebuild();
    std::vector<FileDiff> files_;
    QString note_;
    Icon empty_icon_ = Icon::GitCompare;
    QString empty_hint_ = QStringLiteral("Changes in the folder show here");
    std::size_t selected_ = 0;
    bool split_ = false;
    std::set<std::size_t> open_;
    QListWidget* list_;
    QWidget* body_;
};

class FilesPane : public QWidget {
    Q_OBJECT
  public:
    explicit FilesPane(QWidget* parent = nullptr);
    void set_root(const std::filesystem::path& root);
    // Re-lists the loaded directories, keeping what was expanded.
    void refresh();
    // The listed files, relative to the root, `/` separated.
    [[nodiscard]] QStringList visible() const;

  private:
    void load(QTreeWidgetItem* dir);
    std::filesystem::path root_;
    QTreeWidget* tree_;
};

} // namespace loa::ui
