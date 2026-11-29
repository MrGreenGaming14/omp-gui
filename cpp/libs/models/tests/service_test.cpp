#include <doctest/doctest.h>

#include <fstream>
#include <latch>

#include "loa/models/service.hpp"
#include "loa/runtime/fs.hpp"

using namespace loa;
using namespace loa::models;
namespace c = contracts;

namespace {

constexpr std::string_view EFFORTS[] = {"low", "high"};

struct Fake {
    std::vector<c::Provider> providers = {{"zeta", "Zeta", true, false}, {"anth", "Anthropic", true, true}, {"gone", "Gone", false, false}};
    bool other_signed_in = false;
    c::ModelSettings other_model{"m1", "low"};
    std::vector<std::int64_t> logged_out;
};

Parts parts(Fake& f, const std::filesystem::path& dir) {
    c::AccountOps o;
    o.providers = [&f] { return Result<std::vector<c::Provider>>(f.providers); };
    o.models = [] {
        return Result<std::vector<c::HarnessModel>>(std::vector<c::HarnessModel>{{"anth/opus", "Opus", "anth", {}}, {"zeta/z1", "Z1", "zeta", {}}});
    };
    o.login_provider = [](const std::string& p, c::LoginChannel& ch) -> Result<> {
        if (p == "wait") {
            while (!ch.next(std::chrono::milliseconds(10))) {}
            ch.update(c::login::Cancelled{});
            return fail(Errc::cancelled, "cancelled");
        }
        ch.update(c::login::Succeeded{});
        return {};
    };
    o.credentials = [](const std::string&) {
        return Result<std::vector<c::StoredCredential>>(std::vector<c::StoredCredential>{{1, "a", "", false}, {2, "b", "", true}});
    };
    o.logout_credential = [&f](const std::string&, std::int64_t id) -> Result<std::optional<std::string>> {
        f.logged_out.push_back(id);
        return std::optional<std::string>("env");
    };
    c::AccountOps other;
    other.status = [&f]() -> c::SignInState { return f.other_signed_in ? c::SignInState(c::SignedIn{}) : c::SignedOut{}; };
    other.login = [](c::LoginKind, c::LoginChannel& ch) -> Result<> { ch.update(c::login::Succeeded{}); return {}; };
    other.logout = [] { return Result<>{}; };
    other.efforts = EFFORTS;
    other.read_model = [&f] { return Result<c::ModelSettings>(f.other_model); };
    other.write_model = [&f](const c::ModelSettings& m) { f.other_model = m; return Result<>{}; };
    Parts p{.accounts = {{{"omp", "omp", "", "", {}}, o}, {{"cc", "Claude", "", "", {}}, other}}, .files = omp::OmpFiles{dir}};
    p.validator.config = [](std::string, auto) { return Result<>{}; };
    p.validator.models = [](std::string) { return Result<>{}; };
    p.env = [](std::string_view) { return false; };
    return p;
}

std::vector<c::LoginUpdate> run_login(Service& s, omp::ProviderKey key, bool cancel = false) {
    std::vector<c::LoginUpdate> got;
    std::latch done(1);
    s.login(key, [&](c::LoginUpdate u) {
        const bool last = !std::holds_alternative<c::login::Url>(u) && !std::holds_alternative<c::login::Progress>(u) &&
                          !std::holds_alternative<c::login::Prompt>(u);
        got.push_back(std::move(u));
        if (last) done.count_down();
    });
    if (cancel) s.cancel(key);
    done.wait();
    return got;
}

} // namespace

TEST_CASE("providers, credentials and sign out") {
    auto tmp = runtime::TempDir::create().value();
    Fake f;
    Service s(parts(f, tmp.path()));
    std::vector<std::string> order;
    for (const auto& e : s.providers()) order.push_back(e.key.harness + ":" + e.key.provider);
    CHECK(order == std::vector<std::string>{"omp:anth", "omp:zeta", "omp:gone", "cc:cc"});
    CHECK(std::holds_alternative<omp::auth::Unavailable>(s.providers()[2].auth));

    auto creds = s.credentials({"omp", "anth"}).value();
    CHECK(creds.front().id == 2); // active first
    CHECK(s.credentials({"cc", "cc"}).value().size() == 1);

    struct Row { std::string harness; std::optional<std::int64_t> id; bool ok; };
    for (const auto& r : {Row{"omp", 7, true}, Row{"omp", std::nullopt, false}, Row{"cc", std::nullopt, true}, Row{"cc", 1, false},
                          Row{"nope", std::nullopt, false}}) {
        CAPTURE(r.harness);
        CHECK(s.sign_out({r.harness, r.harness}, r.id).has_value() == r.ok);
    }
    CHECK(f.logged_out == std::vector<std::int64_t>{7});
}

TEST_CASE("logins") {
    auto tmp = runtime::TempDir::create().value();
    Fake f;
    Service s(parts(f, tmp.path()));
    struct Row { omp::ProviderKey key; bool signed_in, cancel; std::size_t outcome; };
    for (const auto& r : {Row{{"omp", "anth"}, false, false, 3}, Row{{"cc", "cc"}, true, false, 3}, Row{{"cc", "cc"}, false, false, 4},
                          Row{{"nope", "x"}, false, false, 4}, Row{{"omp", "wait"}, false, true, 5}}) {
        CAPTURE(r.key.harness);
        f.other_signed_in = r.signed_in;
        CHECK(run_login(s, r.key, r.cancel).back().index() == r.outcome);
    }
}

TEST_CASE("catalog, roles and settings") {
    auto tmp = runtime::TempDir::create().value();
    std::ofstream(tmp.path() / "config.yml") << "modelRoles:\n  default: anth/opus:high\n  smol: \"@default\"\n  task: missing/x\n";
    Fake f;
    Service s(parts(f, tmp.path()));
    auto cat = s.catalog().value();
    CHECK(cat.models.size() == 2);
    CHECK(cat.models[0].provider_name == "Anthropic");
    CHECK(cat.roles == std::vector<omp::RoleModel>{{"default", {"anth", "opus"}}, {"smol", {"anth", "opus"}}});

    auto load = s.load_settings().value();
    CHECK(load.known_models == std::vector<std::string>{"anth/opus", "zeta/z1"});
    REQUIRE(s.assign_role("default", {"zeta", "z1"}));
    CHECK(s.catalog().value().roles[0].model == omp::ModelRef{"zeta", "z1"});

    struct Row { std::string model, effort; bool ok; };
    for (const auto& r : {Row{"m 2", "low", false}, Row{"m2", "max", false}, Row{"m2", "high", true}, Row{"", "", true}}) {
        CAPTURE(r.model);
        auto edit = s.load_settings().value().settings;
        REQUIRE(edit.harnesses.size() == 1);
        edit.harnesses[0].model = r.model;
        edit.harnesses[0].effort = r.effort;
        CHECK(s.save_settings(edit).has_value() == r.ok);
        if (r.ok) CHECK(f.other_model.model == (r.model.empty() ? std::nullopt : std::optional(r.model)));
    }
}
