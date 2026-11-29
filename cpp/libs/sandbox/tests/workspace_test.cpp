// Copied workspaces, isolated checkouts, settings, task arguments and the run log.

#include "fixture.hpp"

namespace json = loa::runtime::json;

TEST_CASE("copy in and out") {
    auto host = std::move(*loa::runtime::TempDir::create());
    write_file(host.path() / "keep.txt", "k");
    write_file(host.path() / "dir/old.txt", "o");
    write_file(host.path() / ".git/HEAD", "ref");
    Stub stub; // the guest root starts empty
    REQUIRE(sb::copy_in(*stub.client, host.path()));
    CHECK(read_file(stub.dir.path() / "dir/old.txt") == "o");
    CHECK_FALSE(fs::exists(stub.dir.path() / ".git"));
    struct Case {
        const char* name;
        const char* guest_script;
        bool ok;
    };
    const Case cases[] = {
        {"edit, add and delete", "printf new > dir/new.txt && rm dir/old.txt && printf K > keep.txt", true},
        {"guest .git never replaces the host's", "mkdir -p .git && printf evil > .git/HEAD", true},
        {"backslash name is refused", "printf x > 'a\\b'", false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            REQUIRE(stub.client->run(sb::ExecRequest::shell(c.guest_script)));
            const auto before = read_file(host.path() / "keep.txt");
            CHECK(sb::copy_out(*stub.client, host.path()).has_value() == c.ok);
            CHECK(read_file(host.path() / ".git/HEAD") == "ref");
            if (!c.ok) CHECK(read_file(host.path() / "keep.txt") == before);
        }
    }
    SUBCASE("round trip result") {
        REQUIRE(stub.client->run(sb::ExecRequest::shell(cases[0].guest_script)));
        REQUIRE(sb::copy_out(*stub.client, host.path()));
        CHECK(read_file(host.path() / "dir/new.txt") == "new");
        CHECK(read_file(host.path() / "keep.txt") == "K");
        CHECK_FALSE(fs::exists(host.path() / "dir/old.txt"));
    }
}

TEST_CASE("isolated checkout patch") {
    auto repo = std::move(*loa::runtime::TempDir::create());
    init_repo(repo.path());
    write_file(repo.path() / "untracked.txt", "u\n"); // uncommitted work reaches the checkout
    auto checkout = sb::Checkout::create(repo.path());
    REQUIRE(checkout);
    CHECK(read_file((*checkout)->path() / "untracked.txt") == "u\n");
    write_file((*checkout)->path() / "a.txt", "one\ntwo\n");
    write_file((*checkout)->path() / "new.txt", "n\n");
    auto patch = (*checkout)->patch();
    REQUIRE(patch);
    CHECK(sb::patch_files(*patch) == std::vector<sb::PatchFile>{{"a.txt", 1, 0, false}, {"new.txt", 1, 0, false}});
    CHECK(read_file(repo.path() / "a.txt") == "one\n"); // the source is untouched
    REQUIRE(sb::apply_patch(repo.path(), *patch));
    CHECK(read_file(repo.path() / "a.txt") == "one\ntwo\n");
    CHECK_FALSE(sb::apply_patch(repo.path(), *patch)); // no longer applies: nothing changes
    const auto root = (*checkout)->root;
    checkout->reset();
    CHECK_FALSE(fs::exists(root));
    CHECK_FALSE(sb::Checkout::create(fs::temp_directory_path()));
}

TEST_CASE("patch_files table") {
    struct Case {
        const char* name;
        std::string_view patch;
        std::vector<sb::PatchFile> files;
    };
    const Case cases[] = {
        {"empty", "", {}},
        {"hunk", "diff --git a/x b/x\n--- a/x\n+++ b/x\n@@ -1 +1,2 @@\n-a\n+b\n+c\n", {{"x", 2, 1, false}}},
        {"rename takes the new name", "diff --git a/old b/new\nrename from old\n", {{"new", 0, 0, false}}},
        {"binary", "diff --git a/i b/i\nGIT binary patch\n", {{"i", 0, 0, true}}},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) { CHECK(sb::patch_files(c.patch) == c.files); }
    }
}

TEST_CASE("config and task arguments") {
    sb::Config config;
    config.vm_disk = "/d.img";
    config.ssh_hosts = {"a", "b"};
    CHECK(sb::Config::from_json(config.to_json()) == config);
    auto dir = std::move(*loa::runtime::TempDir::create());
    CHECK(sb::Config::load(dir.path() / "missing.json") == sb::Config{});
    REQUIRE(config.save(dir.path() / "s.json"));
    CHECK(sb::Config::load(dir.path() / "s.json") == config);

    struct Case {
        const char* name;
        const char* json;
        bool ok;
    };
    const Case cases[] = {
        {"minimal", R"({"task":"t","kind":"local"})", true},
        {"all", R"({"task":"t","kind":"docker","options":{"image":"i","memory_mib":64},"isolation":true,"agent":"a"})", true},
        {"empty task", R"({"task":"  ","kind":"local"})", false},
        {"missing kind", R"({"task":"t"})", false},
        {"unknown kind", R"({"task":"t","kind":"moon"})", false},
        {"u32 overflow", R"({"task":"t","kind":"vm","options":{"cpus":4294967296}})", false},
        {"bad type", R"({"task":"t","kind":"local","isolation":"yes"})", false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) { CHECK(sb::TaskArgs::from_json(*json::parse(c.json)).has_value() == c.ok); }
    }
    auto all = sb::TaskArgs::from_json(*json::parse(cases[1].json));
    REQUIRE(all);
    CHECK((all->kind == sb::Kind::docker && all->isolation && all->options.image == "i" && all->options.memory_mib == 64u));
}

TEST_CASE("run log") {
    sb::RunLog log;
    std::vector<sb::RunEntry> seen;
    log.on_change([&](const sb::RunEntry& e) { seen.push_back(e); });
    log.update(1, [](sb::RunEntry&) {}, sb::Run{.run = 1, .task = "t"});
    CHECK(log.running() == 1);
    log.update(1, [](sb::RunEntry& e) { e.state = sb::Finished{"done", "diff --git a/x b/x\n", {}, false}; });
    CHECK(log.running() == 0);
    CHECK(log.get(1)->pending_patch() == "diff --git a/x b/x\n");
    log.mark_applied(1);
    CHECK_FALSE(log.get(1)->pending_patch());
    log.update(2, [](sb::RunEntry&) {}); // unknown runs are ignored
    CHECK(seen.size() == 3);
    CHECK(log.entries().size() == 1);
}
