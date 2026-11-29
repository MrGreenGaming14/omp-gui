#include <doctest/doctest.h>

#include <atomic>
#include <fstream>
#include <random>
#include <thread>

#include "loa/bus/journal.hpp"
#include "loa/bus/testkit.hpp"
#include "loa/bus/writer.hpp"
#include "loa/core/schema.hpp"
#include "loa/projects/projects.hpp"

using namespace loa;
using namespace loa::projects;
namespace attr = core::attr;
using K = core::ElementKind;
using core::Draft;
using core::Value;
namespace fs = std::filesystem;

namespace {
core::Attrs attrs(std::initializer_list<std::pair<std::string_view, Value>> pairs) {
    core::Attrs out;
    for (const auto& [k, v] : pairs) out.insert_or_assign(std::string(k), v);
    return out;
}

// Live sessions on a bus journaled in a temp store, a service over them and a scripted summarizer.
struct Env {
    fs::path dir = fs::temp_directory_path() / ("loa-proj-" + std::to_string(std::random_device{}()));
    std::shared_ptr<bus::Bus> b = std::make_shared<bus::Bus>();
    bus::Store store = bus::Store::make((fs::create_directories(dir), dir / "sessions")).value();
    std::atomic<int> calls = 0;
    bool failing = false;
    std::mutex m;
    std::vector<RebuildOutcome> outcomes;
    std::optional<Service> service;
    std::map<std::string, std::shared_ptr<bus::SessionWriter>> writers;

    Env() {
        service.emplace(
            b, store, dir / "projects",
            [this](std::optional<std::string> model, const std::string&, const std::string&) -> Result<std::pair<std::string, std::optional<std::string>>> {
                const int n = ++calls;
                if (failing) return fail(Errc::io, "model unavailable");
                return std::pair{R"({"summary":"digest )" + std::to_string(n) + R"( about parsers","decisions":["use yaml"],"files":[{"path":"a.cpp","note":"x"}],"open_items":[],"pointers":["T1"]})",
                                 model.value_or("smol")};
            },
            ServiceConfig{.debounce = std::chrono::milliseconds(20)}, [this](const RebuildOutcome& o) {
                std::lock_guard l(m);
                outcomes.push_back(o);
            });
    }
    ~Env() {
        service.reset();
        fs::remove_all(dir);
    }
    core::NodeId session(const std::string& id, std::optional<std::string> project, const std::string& cwd, std::int64_t at) {
        auto journal = std::make_shared<bus::JournalWriter>(store.create(id).value(), bus::SyncPolicy{});
        bus::NodeKey key;
        key.bytes.fill(1);
        auto& w = writers[id] = b->open({bus::SessionId(id), key, key, core::Dom{}, std::make_unique<bus::JournalPersist>(journal),
                                         std::make_shared<bus::testkit::AllowAll>()}).value();
        auto a = attrs({{attr::ID, Value(id)}, {attr::HARNESS, Value("omp")}, {attr::NODE, Value("n")}, {attr::CREATED, Value(at)}, {attr::CWD, Value(cwd)}});
        if (project) a.insert_or_assign(std::string(attr::PROJECT), Value(*project));
        return w->commit_at(Draft::insert(core::NodeId::DOCUMENT, K::Session, std::move(a)), at).value().node;
    }
    void turn(const std::string& id, core::NodeId root, const std::string& user, std::int64_t ended) {
        auto& w = writers[id];
        auto t = w->commit_at(Draft::insert(root, K::Turn, attrs({{attr::STATUS, Value("done")}, {attr::ENDED, Value(ended)}})), ended).value().node;
        (void)w->commit_at(Draft::insert(t, K::Message, attrs({{attr::ROLE, Value("user")}}), user), ended).value();
        auto c = w->commit_at(Draft::insert(t, K::Call, attrs({{attr::TOOL, Value("bash")}})), ended).value().node;
        (void)w->commit_at(Draft::insert(c, K::Input, {}, std::string("grep parser src/")), ended).value();
    }
    std::vector<RebuildOutcome> wait_for(std::size_t n) {
        for (int i = 0; i < 500; ++i) {
            {
                std::lock_guard l(m);
                if (outcomes.size() >= n) return outcomes;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::lock_guard l(m);
        return outcomes;
    }
};
} // namespace

TEST_CASE("project CRUD, folders and session moves") {
    Env env;
    auto& s = *env.service;
    const auto folder = env.dir / "work";
    fs::create_directories(folder);
    fs::create_directories(env.dir / "other");
    REQUIRE(s.create(" web ", ProjectSettings{.instructions = "be brief", .folder = folder}).value() == folder);
    CHECK(s.create("web", {}).error().code == Errc::already_exists);
    CHECK(s.create("  ", {}).error().code == Errc::invalid_argument);
    CHECK(s.create("tmp", ProjectSettings{.folder = fs::temp_directory_path()}).value() != fs::temp_directory_path());
    env.session("a", "web", (env.dir / "other").string(), 1);
    env.session("b", std::nullopt, "/", 2);
    auto projects = s.projects().value();
    REQUIRE(projects.size() == 2);
    auto web = std::ranges::find(projects, "web", &ProjectSummary::name);
    CHECK(web->sessions == 1);
    CHECK(web->cwd == folder.string());
    CHECK(fs::is_symlink(folder / std::string(LINKS_DIR) / "other")); // folder links synced
    REQUIRE(s.move_session("b", "web"));
    CHECK(s.overview("web").value().sessions.size() == 2);
    CHECK(s.move_session("zzz", "web").error().code == Errc::not_found);
    REQUIRE(s.move_session("b", "  ")); // blank: out of every project
    CHECK(s.overview("web").value().sessions.size() == 1);
    CHECK(s.remove("web").value() == 1);
    CHECK_FALSE(fs::exists(folder / std::string(LINKS_DIR)));
    CHECK(s.settings("web").value() == ProjectSettings{});
}

TEST_CASE("settings and ideas notes refuse outside edits") {
    Env env;
    auto& s = *env.service;
    REQUIRE(s.create("p", {}));
    auto ideas = s.overview("p").value().ideas.value();
    CHECK(ideas.text.empty());
    auto saved = s.save_settings("p", ProjectSettings{.pinned = {{"README.md", "start here"}}, .ideas_in_context = true}, std::pair{ideas.file, std::string("shared idea")});
    REQUIRE(saved);
    REQUIRE(s.settings("p").value().pinned.size() == 1);
    std::ofstream(env.dir / "projects" / "p.ideas.md") << "edited outside";
    CHECK(s.save_settings("p", s.settings("p").value(), std::pair{**saved, std::string("mine")}).error().code == Errc::conflict);
    auto ctx = s.context("p", std::nullopt, "anything").value();
    REQUIRE(ctx);
    CHECK(ctx->find("edited outside") != std::string::npos);
    CHECK(ctx->find("`README.md`: start here") != std::string::npos);
}

TEST_CASE("digest rebuild is debounced, include/exclude, context and search") {
    Env env;
    auto& s = *env.service;
    REQUIRE(s.create("p", {}));
    auto root = env.session("a", "p", "/", 1);
    env.turn("a", root, "fix the parser", 2);
    for (int i = 0; i < 5; ++i) s.notify("a"); // a burst costs one rebuild
    auto out = env.wait_for(1);
    REQUIRE(out.size() == 1);
    CHECK(out[0].error.empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(env.calls == 1);
    auto row = s.overview("p").value().sessions.at(0);
    CHECK(row.digest_state == DigestState::Fresh);
    CHECK(row.digest->files.at(0) == FileNote{"a.cpp", "x"});
    CHECK(row.digest_model == "smol");

    auto other = env.session("b", "p", "/", 3);
    env.turn("b", other, "unrelated", 4);
    auto ctx = s.context("p", "b", "parser").value();
    REQUIRE(ctx);
    CHECK(ctx->find("digest 1 about parsers") != std::string::npos);
    CHECK(s.set_excluded("a", true).value());
    CHECK_FALSE(s.set_excluded("a", true).value());
    CHECK_FALSE(s.context("p", "b", "parser").value()); // excluded digests are left out
    CHECK(s.search("p", {.text = "fix the parser"}).value().total == 0);
    CHECK(s.search("p", {.text = "fix the parser", .include_excluded = true}).value().total == 1);
    REQUIRE(s.set_excluded("a", false).value()); // including again queues a rebuild
    CHECK(env.wait_for(2).at(1).error.empty());

    struct Case {
        const char* name;
        SearchQuery q;
        std::size_t total;
    };
    const Case cases[] = {
        {"phrase", {.text = "FIX the"}, 1},
        {"all words", {.text = "parser fix", .mode = TextMode::AllWords}, 1},
        {"kind scope", {.text = "grep parser", .kind = K::Call}, 2},
        {"attribute", {.attrs = {{"tool", "ba"}}}, 2},
        {"skip own", {.text = "unrelated", .skip_session = "b"}, 0},
        {"paged", {.kind = K::Message, .limit = 1}, 2},
    };
    for (const auto& c : cases) SUBCASE(c.name) CHECK(s.search("p", c.q).value().total == c.total);
    auto page = s.search("p", {.kind = K::Message, .limit = 1}).value();
    CHECK(page.hits.size() == 1);
    CHECK(s.search("p", {.kind = K::Message, .limit = 1, .cursor = page.next_cursor}).value().next_cursor == std::nullopt);
    CHECK(s.search("p", {}).error().code == Errc::invalid_argument);

    auto read = s.read("p", "a", std::nullopt, 0, 64).value();
    CHECK(read.text.starts_with("session #"));
    CHECK(read.next_offset);
    CHECK(s.read("other", "a", std::nullopt, 0, 0).error().code == Errc::not_found);
    CHECK(s.tools()->specs().size() == 2);

    env.failing = true;
    env.turn("a", root, "more", 5);
    s.notify("a");
    auto failed = env.wait_for(3).at(2);
    CHECK(failed.error.find("model unavailable") != std::string::npos);
    auto rows = s.overview("p").value().sessions;
    CHECK(std::ranges::find(rows, "a", &SessionRow::id)->digest_state == DigestState::Stale); // old digest kept, flagged stale
}
