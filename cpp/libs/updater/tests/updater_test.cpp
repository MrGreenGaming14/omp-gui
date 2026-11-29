#include <doctest/doctest.h>

#include "support.hpp"

using namespace loa::updater;

namespace {
Version v(std::string_view s) { return *Version::parse(s); }
ProductSpec product(std::string id, Feed feed, std::optional<Version> running = std::nullopt, ProductKind::Kind kind = ProductKind::Kind::Harness) {
    return {{id, {kind}, std::move(feed), Prereleases::Stable, id + "-{version}"}, id, {running, "/nonexistent/" + id}, std::nullopt, {}};
}
} // namespace

TEST_CASE("version and feed table") {
    std::vector<Release> releases;
    for (auto s : {"1.0.0", "1.2.0", "2.0.0-rc.1", "1.1.0"}) releases.push_back({"p", v(s), std::string("notes ") + s});
    struct Case {
        const char* name;
        std::string current;
        Prereleases policy;
        std::optional<std::string> pin;
        std::optional<std::string> expected;
    };
    const Case cases[] = {
        {"newest stable", "1.0.0", Prereleases::Stable, {}, "1.2.0"},
        {"prerelease", "1.0.0", Prereleases::Include, {}, "2.0.0-rc.1"},
        {"up to date", "1.2.0", Prereleases::Stable, {}, {}},
        {"pin", "1.0.0", Prereleases::Stable, "1.1.0", "1.1.0"},
        {"pinned current", "1.1.0", Prereleases::Stable, "1.1.0", {}},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto pin = c.pin ? std::optional(v(*c.pin)) : std::nullopt;
            const auto* r = newest(releases, v(c.current), c.policy, pin ? &*pin : nullptr);
            CHECK((r ? std::optional(r->version.to_string()) : std::nullopt) == c.expected);
        }
    }
    CHECK(changelog_text(releases, v("1.0.0"), v("1.2.0")) == "## 1.1.0\n\nnotes 1.1.0\n\n## 1.2.0\n\nnotes 1.2.0\n");

    FakeFeed feed;
    feed.release("tool", "1.1.0", "fix", "bytes");
    feed.npm("pkg", "2.0.0", {{"1.0.0", false}, {"1.5.0", true}, {"2.0.0", false}, {"3.0.0", false}});
    auto gh = fetch(product("tool", {Feed::Type::GitHub, "acme", "tool"}).product, nullptr, feed.base, std::nullopt);
    REQUIRE_MESSAGE(gh, gh.error().msg);
    REQUIRE(gh->feed.releases.size() == 1);
    CHECK(gh->feed.releases[0].artifact->checksum->hex == sha256("bytes"));
    auto again = fetch(product("tool", {Feed::Type::GitHub, "acme", "tool"}).product, &gh->feed, feed.base, std::nullopt);
    CHECK(again->not_modified);
    auto npm = fetch(product("pkg", {Feed::Type::Npm, {}, {}, "pkg"}).product, nullptr, feed.base + "/npm", std::nullopt).value();
    std::vector<std::string> versions;
    for (const auto& r : npm.feed.releases) versions.push_back(r.version.to_string());
    CHECK(versions == std::vector<std::string>{"1.0.0", "2.0.0"}); // deprecated and above-latest left out
    CHECK(npm.feed.releases[0].artifact->checksum == Checksum{Checksum::Algorithm::Sha512, sha512("x").first});
    CHECK(parse_alpn("omp/session/3")->second == 3);
    CHECK_FALSE(parse_alpn("omp/session/x"));
}

TEST_CASE("unpack refuses escapes") {
    struct Case {
        const char* name;
        std::vector<std::pair<std::string, std::string>> entries;
        bool ok;
    };
    const Case cases[] = {
        {"plain", {{"bin/tool", "x"}, {"bin/link", "->tool"}}, true},
        {"dotdot", {{"../evil", "x"}}, false},
        {"absolute", {{"/evil", "x"}}, false},
        {"escaping link", {{"link", "->../../etc"}}, false},
        {"absolute link", {{"link", "->/etc/passwd"}}, false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            TempDir dir;
            std::ofstream(dir.path / "a.tgz", std::ios::binary) << tgz(c.entries);
            auto r = unpack(ArchiveFormat::TarGz, dir.path / "a.tgz", dir.path / "payload");
            CHECK(bool(r) == c.ok);
        }
    }
}

TEST_CASE("stage, signature, swap and rollback") {
    TempDir root;
    FakeFeed feed;
    Signer signer, other;
    const auto key = parse_public_key(signer.public_hex()).value();
    const auto stranger = parse_public_key(other.public_hex()).value();
    CHECK_FALSE(parse_public_key("abcd"));
    TurnGate turns;
    for (auto version : {"1.0.0", "1.1.0"}) {
        const std::string bytes = std::string("#!/bin/sh\necho ") + version + "\n";
        const Release r{"tool", v(version), "", {}, Artifact{"tool", feed.file(std::string("t") + version, bytes), bytes.size(),
                        Checksum{Checksum::Algorithm::Sha256, sha256(bytes)}, ArchiveFormat::Raw, feed.file(std::string("s") + version, signer.sign(bytes))}};
        auto s = stage(root.path, r);
        REQUIRE_MESSAGE(s, s.error().msg);
        CHECK(std::filesystem::is_regular_file(s->payload() / "tool"));
        CHECK(verify_staged(*s, std::span(&key, 1)));
        CHECK(verify_staged(*s, std::span(&stranger, 1)).error().code == loa::Errc::rejected);
        REQUIRE(swap(root.path, "tool", r.version, std::span(&key, 1), true, turns).value().type == SwapOutcome::Type::Swapped);
    }
    CHECK(active(root.path, "tool").value()->previous == v("1.0.0"));
    CHECK(swap(root.path, "tool", v("1.1.0"), {}, false, turns)->type == SwapOutcome::Type::AlreadyActive);
    CHECK(swap(root.path, "tool", v("9.0.0"), {}, false, turns).error().code == loa::Errc::not_found);
    turns.begin();
    CHECK(rollback(root.path, "tool", {}, false, turns)->type == SwapOutcome::Type::Deferred);
    turns.end();
    auto back = rollback(root.path, "tool", {}, true, turns); // signed: needs a trusted key
    CHECK(back.error().code == loa::Errc::rejected);
    back = rollback(root.path, "tool", std::span(&key, 1), true, turns);
    CHECK(back->to == v("1.0.0"));

    const Release bad{"tool", v("2.0.0"), "", {}, Artifact{"tool", feed.file("bad", "x"), 1, Checksum{Checksum::Algorithm::Sha256, sha256("y")}}};
    CHECK(stage(root.path, bad).error().code == loa::Errc::corrupt);
    CHECK(stage(root.path, Release{"tool", v("3.0.0")}).error().code == loa::Errc::not_found);
}

TEST_CASE("gate table") {
    const json::Value old_bash = json::Object{{"properties", json::Object{{"command", json::Object{{"type", "string"}}}}}};
    const json::Value renamed = json::Object{{"properties", json::Object{{"cmd", json::Object{{"type", "string"}}}}}};
    struct Case {
        const char* name;
        CheckResult result;
        Verdict verdict;
    };
    const UsedTools used{{"bash", {"command"}}};
    const Case cases[] = {
        {"tools same", check_tool_schemas({{"bash", old_bash}}, {{"bash", old_bash}}, used), Verdict::Pass},
        {"tool renamed field", check_tool_schemas({{"bash", old_bash}}, {{"bash", renamed}}, used), Verdict::Harmful},
        {"tool removed", check_tool_schemas({{"bash", old_bash}}, {}, used), Verdict::Harmful},
        {"session migrated", check_session_format(1, 3, {{1, 2}, {2, 3}}), Verdict::Pass},
        {"session no path", check_session_format(1, 4, {{1, 2}}), Verdict::Harmful},
        {"config ok", check_config_schema({"a.b"}, {{}, {"a"}, {}}), Verdict::Pass},
        {"config removed", check_config_schema({"x"}, {}), Verdict::Harmful},
        {"rpc ok", check_rpc_protocol({1, 3}, 1, 2), Verdict::Pass},
        {"rpc none", check_rpc_protocol({3}, 1, 2), Verdict::Harmful},
    };
    for (const auto& c : cases) SUBCASE(c.name) CHECK(c.result.verdict == c.verdict);
    CHECK(check_tool_schemas({{"bash", old_bash}}, {{"bash", renamed}}, used).details[0].find("likely renamed command -> cmd") != std::string::npos);
    CHECK(parse_review("```json\n{\"breaking\":[\"x\"],\"removed\":[]}\n```").value().breaking.size() == 1);
    CHECK_FALSE(parse_review("{\"breaking\":[],\"removed\":[],\"other\":1}"));

    const auto gates = OmpGates::defaults();
    GateProbes probes{
        [&](const Path& p) -> loa::Result<std::vector<ToolSchema>> { return std::vector<ToolSchema>{{"bash", p == "new" ? renamed : old_bash}}; },
        [](const Path&) -> loa::Result<std::uint32_t> { return 2u; },
        [](const Path&) -> loa::Result<ConfigSchema> { return loa::fail(loa::Errc::timeout, "slow"); },
        [](const Path&) -> loa::Result<std::vector<std::uint32_t>> { return std::vector<std::uint32_t>{2}; },
        [](const Path&) -> loa::Result<std::vector<ContractFailure>> { return std::vector<ContractFailure>{}; },
        [](const Path&, const std::string&) -> loa::Result<ChangelogReview> { return ChangelogReview{{}, {"tool x"}}; },
    };
    auto report = run_gates("omp", v("1.0.0"), v("1.1.0"), {"old", "new", &probes, &gates, Path("reviewer"), "notes"});
    std::map<GateCheck, Verdict> verdicts;
    for (const auto& c : report.checks) verdicts[c.check] = c.verdict;
    CHECK(verdicts == std::map<GateCheck, Verdict>{{GateCheck::ToolSchemas, Verdict::Harmful}, {GateCheck::SessionFormat, Verdict::Pass},
                                                   {GateCheck::ConfigSchema, Verdict::Harmful}, {GateCheck::RpcProtocol, Verdict::Pass},
                                                   {GateCheck::ContractTests, Verdict::Pass}, {GateCheck::Changelog, Verdict::Harmful}});
    UpdaterState state;
    CHECK_FALSE(record(state, report, 1));
    CHECK(apply_choice(state, "omp", v("1.0.0"), HoldChoice::Wait) == std::nullopt);
    CHECK_FALSE(offer_allowed(state, "omp", v("1.1.0")));
    CHECK(loa::settings::from_json<UpdaterState>(loa::settings::to_json(state)).value() == state);
}

TEST_CASE("updater service check, stage, gate, swap") {
    TempDir root;
    FakeFeed feed;
    feed.release("tool", "1.1.0", "", "#!/bin/sh\necho tool 1.1.0\n");
    auto spec = product("tool", {Feed::Type::GitHub, "acme", "tool"}, v("1.0.0"));
    UpdaterConfig config{root.path, {spec}};
    config.github_api = feed.base;
    auto updater = Updater::open(config).value();
    CHECK(updater.check("tool").value()->version == v("1.1.0"));
    CHECK(updater.check("nope").error().code == loa::Errc::not_found);
    CHECK(updater.stage("tool").value() == v("1.1.0"));
    CHECK(updater.gate("tool").value().is_clean()); // no gates configured
    TurnGate turns;
    CHECK(updater.swap("tool", turns).value().type == SwapOutcome::Type::Swapped);
    auto overview = updater.overview();
    REQUIRE(overview.products.size() == 1);
    CHECK(overview.products[0].restart_required);
    CHECK(overview.products[0].staged == std::vector<Version>{v("1.1.0")});
    REQUIRE(updater.set_pins({{"tool", v("1.0.0")}}));
    CHECK(Updater::open(config).value().overview().products[0].pin == v("1.0.0")); // state persisted
}
