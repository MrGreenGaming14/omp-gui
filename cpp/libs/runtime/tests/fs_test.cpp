#include <doctest/doctest.h>

#include <algorithm>
#include <fstream>

#include "loa/runtime/fs.hpp"

using namespace loa::runtime;
namespace stdfs = std::filesystem;

namespace {
void put(const stdfs::path& p, std::string_view text) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}
} // namespace

TEST_CASE("gitignore match") {
    struct Case {
        const char* pattern;
        const char* path;
        bool is_dir;
        gitignore::Match expected;
    };
    using enum gitignore::Match;
    const Case cases[] = {
        {"*.log", "a.log", false, ignore},
        {"*.log", "deep/dir/a.log", false, ignore},
        {"*.log\n!keep.log", "keep.log", false, whitelist},
        {"build/", "build", true, ignore},
        {"build/", "build", false, none},
        {"/root.txt", "sub/root.txt", false, none},
        {"/root.txt", "root.txt", false, ignore},
        {"a/**/b", "a/x/y/b", false, ignore},
        {"**/c", "x/c", false, ignore},
        {"f?o", "foo", false, ignore},
        {"[ab].txt", "c.txt", false, none},
        {"# comment\n\n", "comment", false, none},
        {"\\#lit", "#lit", false, ignore},
        {"[unclosed", "[unclosed", false, none},
    };
    for (const auto& c : cases) {
        SUBCASE((std::string(c.pattern) + " ~ " + c.path).c_str()) {
            CHECK(gitignore::Gitignore::parse("/r", c.pattern).matched(c.path, c.is_dir) == c.expected);
        }
    }
}

TEST_CASE("gitignore list_dir") {
    auto dir = TempDir::create();
    REQUIRE(dir);
    const auto& root = dir->path();
    stdfs::create_directories(root / ".git" / "info");
    put(root / ".gitignore", "*.o\nout/\n");
    put(root / ".git" / "info" / "exclude", "secret\n");
    put(root / "src" / ".ignore", "gen.c\n");
    for (auto f : {"a.c", "a.o", "secret", "src/gen.c", "src/main.c"}) put(root / f, "");
    stdfs::create_directories(root / "out");
    auto names = [](const stdfs::path& p) {
        std::vector<std::string> out;
        const auto listed = gitignore::list_dir(p);
        for (const auto& e : *listed) out.push_back(e.name + (e.is_dir ? "/" : ""));
        std::ranges::sort(out);
        return out;
    };
    CHECK(names(root) == std::vector<std::string>{".gitignore", "a.c", "src/"});
    CHECK(names(root / "src") == std::vector<std::string>{".ignore", "main.c"});
}

TEST_CASE("files") {
    auto dir = TempDir::create();
    REQUIRE(dir);
    const auto& root = dir->path();
    const auto file = root / "sub" / "f.txt";

    REQUIRE(fs::write_atomic(file, "one"));
    CHECK(*fs::read_optional(file) == std::optional<std::string>("one"));
    CHECK(*fs::read_optional(root / "missing") == std::nullopt);

    auto snap = fs::Snapshot::load(file);
    REQUIRE(snap);
    REQUIRE(fs::write_atomic(file, "theirs"));
    CHECK(*snap->save("mine") == false);
    auto fresh = fs::Snapshot::load(file);
    CHECK(*fresh->save("mine") == true);

    struct Case {
        const char* rel;
        bool ok;
    };
    const Case confine_cases[] = {{"sub/f.txt", true}, {"new/x", true}, {"../x", false}, {"/etc/passwd", false}};
    for (const auto& c : confine_cases) {
        SUBCASE(c.rel) {
            auto r = fs::confine(root, c.rel);
            CHECK(r.has_value() == c.ok);
            if (!c.ok) CHECK(r.error().code == loa::Errc::permission_denied);
        }
    }

    REQUIRE(fs::write_executable(root / "tool", "#!/bin/sh\n"));
    CHECK(fs::is_executable(root / "tool"));
    CHECK(fs::which_in("tool", root.string()) == root / "tool");
    CHECK(fs::which_in("tool", "/nonexistent") == std::nullopt);
    CHECK(fs::which("sh").has_value());

    stdfs::path tmp_path;
    {
        auto tmp = TempFile::create(root);
        REQUIRE(tmp);
        tmp_path = tmp->path();
        REQUIRE(tmp->write_all("x"));
        CHECK(stdfs::exists(tmp_path));
    }
    CHECK_FALSE(stdfs::exists(tmp_path));
}
