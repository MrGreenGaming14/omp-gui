#include <doctest/doctest.h>

#include <chrono>
#include <thread>

#include "loa/settings/settings.hpp"
#include "support.hpp"

using namespace loa::settings;

namespace {
Config full() {
    Config c;
    c.appearance = {"nord", "accent = \"#ff8800\""};
    c.pinned = {"s1", "s2"};
    c.pinned_projects = {"p"};
    c.active_project = ActiveProject{"web", "/work/web"};
    c.project_tabs = true;
    c.harness = {"claude", {{"omp", "/opt/omp"}}, "yolo"};
    c.network = {4000, "https://relay.example", {false, true}};
    c.updater = {60, {{"omp", "1.2.3"}}, "tok", {"abcd"}};
    c.unattended.approval = DecisionDefault{30, "deny", "away"};
    c.unattended.form = DecisionDefault{5, "{\"a\":1}", std::nullopt};
    c.surfaces = {false, BrowserCapture::VirtualDisplay};
    c.mcp_servers["fs"] = McpServer{true, "mcp-fs", {"--root", "/"}, {{"K", "V"}}, std::nullopt, {}};
    c.mcp_servers["web"] = McpServer{false, std::nullopt, {}, {}, "https://mcp.example", {{"Auth", "x"}}};
    c.remote_hosts["box"] = RemoteHost{"box.local", "me", 2222, "jump", {"/srv"}, false, true, true};
    c.projects["p1"] = ProjectSettings{"be nice", {"README.md"}, "slow", 100, {"bash"}, {{"fs", {"write"}}}};
    return c;
}
} // namespace

TEST_CASE("config round trip over all field types") {
    auto text = encode(full());
    REQUIRE(text);
    auto back = decode(*text);
    REQUIRE_MESSAGE(back, back.error().msg);
    CHECK(*back == full());
    CHECK(decode("version = 1\n").value() == Config{});
}

TEST_CASE("unknown keys survive a round trip") {
    const std::string text = R"(version = 1
future = "x"
when = 1979-05-27T07:32:00Z
[network]
x-mtu = 1400
[mcp_servers.fs]
command = "fs"
x-extra = true
)";
    auto c = decode(text);
    REQUIRE_MESSAGE(c, c.error().msg);
    CHECK(c->mcp_servers.at("fs").command == "fs");
    auto out = encode(*c).value();
    for (std::string key : {"future = \"x\"", "when = 1979-05-27T07:32:00Z", "x-mtu = 1400", "x-extra = true"}) CHECK_MESSAGE(out.find(key) != std::string::npos, key);
    CHECK(decode(out).value() == *c);
    c->mcp_servers.clear(); // a key whose parent is gone goes with it
    CHECK(encode(*c).value().find("x-extra") == std::string::npos);
}

TEST_CASE("decode errors") {
    struct Case {
        const char* name;
        std::string text;
        loa::Errc code;
        std::string where;
    };
    const Case cases[] = {
        {"bad toml", "version = = 1", loa::Errc::parse, ""},
        {"no version", "theme = \"x\"", loa::Errc::invalid_argument, "version"},
        {"newer", "version = 2", loa::Errc::unsupported, "version 2"},
        {"wrong type", "version = 1\nproject_tabs = 3", loa::Errc::invalid_argument, "project_tabs"},
        {"missing required", "version = 1\n[active_project]\nname = \"a\"", loa::Errc::invalid_argument, "cwd"},
        {"bad enum", "version = 1\n[surfaces]\nbrowser_capture = \"x\"", loa::Errc::invalid_argument, "browser_capture"},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto r = decode(c.text);
            REQUIRE_FALSE(r);
            CHECK(r.error().code == c.code);
            CHECK_MESSAGE(r.error().msg.find(c.where) != std::string::npos, r.error().msg);
        }
    }
}

TEST_CASE("validation rules") {
    struct Case {
        const char* name;
        void (*edit)(Config&);
        std::string key;
    };
    const Case cases[] = {
        {"harness", [](Config& c) { c.harness.default_ = " "; }, "harness.default"},
        {"executable", [](Config& c) { c.harness.executables["x"] = ""; }, "harness.executables.x"},
        {"port", [](Config& c) { c.network.port = 0; }, "network.port"},
        {"relay", [](Config& c) { c.network.relay = "ftp://x"; }, "network.relay"},
        {"interval", [](Config& c) { c.updater.check_interval_secs = 0; }, "updater.check_interval_secs"},
        {"pin", [](Config& c) { c.updater.pins["omp"] = ""; }, "updater.pins.omp"},
        {"approval answer", [](Config& c) { c.unattended.approval = DecisionDefault{1, "maybe", {}}; }, "unattended.approval.answer"},
        {"form answer", [](Config& c) { c.unattended.form = DecisionDefault{1, "[1]", {}}; }, "unattended.form.answer"},
        {"timeout", [](Config& c) { c.unattended.plan = DecisionDefault{0, "approve", {}}; }, "unattended.plan.answer"},
        {"mcp both", [](Config& c) { c.mcp_servers["s"] = McpServer{true, "a", {}, {}, "http://b", {}}; }, "mcp_servers.s"},
        {"mcp none", [](Config& c) { c.mcp_servers["s"] = McpServer{}; }, "mcp_servers.s"},
        {"remote path", [](Config& c) { c.remote_hosts["h"] = RemoteHost{.host = "h", .allowed_paths = {"/a/../b"}}; }, "remote_hosts.h"},
        {"budget", [](Config& c) { c.projects["p"].token_budget = 0; }, "projects.p"},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            Config config;
            c.edit(config);
            auto r = config.validate();
            REQUIRE_FALSE(r);
            CHECK_MESSAGE(r.error().msg.starts_with(c.key + ":"), r.error().msg);
        }
    }
}

TEST_CASE("store load, edit, save and watch") {
    TempDir dir;
    auto store = Store::in_dir(dir.path);
    CHECK(store.load().value() == Config{});
    REQUIRE(store.edit([](Config& c) { c.project_tabs = true; }));
    CHECK(store.load().value().project_tabs);
    CHECK(store.edit([](Config& c) { return c.pinned.size(); }).value() == 0);
    CHECK_FALSE(store.save([] { Config c; c.network.port = 0; return c; }()));

    std::mutex m;
    std::optional<Config> seen;
    store.watch([&](const Config& c) { std::lock_guard l(m); seen = c; }, std::chrono::milliseconds(10));
    auto later = Store(store.path()); // another writer
    REQUIRE(later.edit([](Config& c) { c.pinned = {"x", "longer-id-changes-size"}; }));
    for (int i = 0; i < 300; ++i) {
        {
            std::lock_guard l(m);
            if (seen) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::lock_guard l(m);
    REQUIRE(seen);
    CHECK(seen->pinned.size() == 2);
}
