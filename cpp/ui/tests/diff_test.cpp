#include <doctest/doctest.h>

#include <cstdlib>
#include <string>

#include <QPushButton>

#include "panel/diff.hpp"
#include "support/fixtures.hpp"

using namespace loa::ui;
using Tag = DiffLine::Tag;

namespace {

const char* const GIT = "diff --git a/src/a.txt b/src/a.txt\n"
                        "index 1..2 100644\n"
                        "--- a/src/a.txt\n"
                        "+++ b/src/a.txt\n"
                        "@@ -1,3 +1,3 @@ fn main\n"
                        " one\n"
                        "-two words here\n"
                        "+two other here\n"
                        " three\n"
                        "diff --git a/new.txt b/new.txt\n"
                        "new file mode 100644\n"
                        "--- /dev/null\n"
                        "+++ b/new.txt\n"
                        "@@ -0,0 +1,2 @@\n"
                        "+x\n"
                        "+y\n"
                        "diff --git a/img.png b/img.png\n"
                        "Binary files a/img.png and b/img.png differ\n";

// A hunk whose ten unchanged lines lead to one change.
std::string long_run() {
    std::string s = "--- a/f\n+++ b/f\n@@ -1,11 +1,11 @@\n";
    for (int i = 0; i < 10; ++i) s += " same " + std::to_string(i) + "\n";
    return s + "-old\n+new\n";
}

} // namespace

TEST_CASE("parse_unified: git files, line numbers, new and binary files") {
    const auto files = parse_unified(GIT);
    REQUIRE(files);
    REQUIRE(files->size() == 3);
    const auto& a = (*files)[0];
    CHECK(a.path() == "src/a.txt");
    CHECK(a.count(Tag::Hunk) == 1);
    CHECK(a.count(Tag::Delete) == 1);
    CHECK(a.count(Tag::Insert) == 1);
    CHECK(a.lines[0].text == " fn main");
    CHECK(a.lines[1].old_no == 1u);
    CHECK(a.lines[1].new_no == 1u);
    CHECK(a.lines[2].old_no == 2u);
    CHECK_FALSE(a.lines[2].new_no);
    CHECK(a.lines[3].new_no == 2u);
    // Only the changed word is emphasized.
    REQUIRE(a.lines[2].emphasis.size() == 1);
    const auto [b, e] = a.lines[2].emphasis[0];
    CHECK(a.lines[2].text.substr(b, e - b) == "words");
    const auto& n = (*files)[1];
    CHECK(n.old_path.empty());
    CHECK(n.path() == "new.txt");
    CHECK(n.count(Tag::Insert) == 2);
    CHECK((*files)[2].binary);
}

TEST_CASE("parse_unified: errors name the line") {
    struct Case {
        const char* text;
        const char* needle;
    };
    for (const auto& c : {Case{"--- a/f\n+++ b/f\n@@ nonsense\n", "line 3"}, Case{"@@ -1 +1 @@\n x\n", "line 1"},
                          Case{"--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@\n x\n", "ends inside"},
                          Case{"--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n x\n?\n", "ended early"}}) {
        CAPTURE(c.text);
        const auto r = parse_unified(c.text);
        REQUIRE_FALSE(r);
        CHECK(r.error().to_string().find(c.needle) != std::string::npos);
    }
    const auto empty = parse_unified("just text\n");
    REQUIRE(empty);
    CHECK(empty->empty());
}

TEST_CASE("diff_rows folds long unchanged runs unless opened") {
    const auto files = parse_unified(long_run());
    REQUIRE(files);
    const auto& f = files->front();
    const auto rows = diff_rows(f, false, {});
    // Hunk, fold of seven, three context lines, the delete and the insert.
    REQUIRE(rows.size() == 7);
    CHECK(rows[1].fold == 1);
    CHECK(rows[1].hidden == 10 - CONTEXT);
    CHECK_FALSE(rows[1].left);
    CHECK(diff_rows(f, false, {1}).size() == 13);
    // Split view pairs the delete with the insert on one row.
    const auto split = diff_rows(f, true, {});
    REQUIRE(split.size() == 6);
    CHECK(split.back().left == f.lines.size() - 2);
    CHECK(split.back().right == f.lines.size() - 1);
}

TEST_CASE("DiffPane shows parsed files and errors offscreen") {
    test::app();
    DiffPane pane;
    pane.show();
    pane.show_diff(parse_unified(GIT));
    test::pump();
    pane.show_diff(parse_unified("@@ broken"));
    test::pump();
    CHECK(pane.isVisible());
}

TEST_CASE("DiffPane lists untracked files as added") {
    test::app();
    test::TempDir dir;
    const auto q = "'" + dir.path.string() + "'";
    REQUIRE(std::system(("cd " + q + " && git init -q && echo a > f.txt && git add f.txt && git -c user.name=t -c user.email=t@t commit -qm i"
                         " && echo new > n.txt").c_str()) == 0);
    DiffPane pane;
    pane.refresh(dir.path);
    bool listed = false;
    for (int i = 0; i < 100 && !listed; ++i) {
        test::pump(20);
        for (auto* b : pane.findChildren<QPushButton*>()) listed = listed || b->text() == QStringLiteral("n.txt");
    }
    CHECK(listed);
}
