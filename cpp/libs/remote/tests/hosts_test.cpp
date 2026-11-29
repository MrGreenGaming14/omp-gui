// Config resolution, known_hosts, path rules, prompts and the audit log.

#include "fixture.hpp"

namespace {

// A fixed table; unknown hosts resolve to themselves on port 22 as `me`.
rm::Resolver table(std::map<std::string, rm::ResolvedHost> hosts) {
    return [hosts](std::string_view host, std::optional<std::string_view> u, std::optional<std::uint16_t> p) -> loa::Result<rm::ResolvedHost> {
        auto it = hosts.find(std::string(host));
        auto r = it != hosts.end() ? it->second : rm::ResolvedHost{std::string(host), "me", 22};
        if (u) r.user = *u;
        if (p) r.port = *p;
        return r;
    };
}

std::string chain_of(const rm::Host& h) {
    std::string out;
    for (const auto& e : h.jumps) out += e.user + "@" + e.hostname + ":" + std::to_string(e.port) + ">";
    return out + h.target.user + "@" + h.target.hostname + ":" + std::to_string(h.target.port);
}

} // namespace

TEST_CASE("resolve table") {
    const auto resolver = table({{"web", {"10.0.0.5", "deploy", 2222, "bastion"}},
                                 {"bastion", {"b.example", "ops", 22}},
                                 {"loop", {"l", "me", 22, "loop2"}},
                                 {"loop2", {"l2", "me", 22, "loop"}}});
    struct Case {
        const char* name;
        rm::RemoteHost entry;
        std::string chain; // empty: an error
    };
    const Case cases[] = {
        {"plain", {.host = "h"}, "me@h:22"},
        {"entry user and port win", {.host = "web", .user = "root", .port = 22}, "ops@b.example:22>root@10.0.0.5:22"},
        {"config ProxyJump", {.host = "web"}, "ops@b.example:22>deploy@10.0.0.5:2222"},
        {"entry jump list", {.host = "h", .proxy_jump = "u@j1:2200,[::1]:23"}, "u@j1:2200>me@::1:23>me@h:22"},
        {"jump none", {.host = "web", .proxy_jump = "none"}, "deploy@10.0.0.5:2222"},
        {"bad jump port", {.host = "h", .proxy_jump = "j:0"}, ""},
        {"cycle", {.host = "loop"}, ""},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto h = rm::resolve_host("n", c.entry, resolver);
            CHECK(h.has_value() == !c.chain.empty());
            if (h) CHECK(chain_of(*h) == c.chain);
        }
    }
    auto h = rm::resolve_host("n", {.host = "h", .allowed_paths = {"/srv"}, .read_only = false, .commands = true, .auto_approve = true}, resolver);
    CHECK((h->limits.allowed_paths == std::vector<std::string>{"/srv"} && h->limits.auto_approve_commands && !h->limits.read_only));
    const auto alias = rm::entry_for_alias("x");
    CHECK((alias.host == "x" && alias.read_only && !alias.commands && alias.allowed_paths.empty()));

    loa::runtime::TempDir dir = std::move(*loa::runtime::TempDir::create());
    spit(dir.path() / "config", "Host Web db *.wild !neg\n  HostName x\nInclude extra\n");
    spit(dir.path() / "extra", "Host web other\n");
    CHECK(rm::ssh_aliases(dir.path() / "config") == std::vector<std::string>{"web", "db", "other"});
    if (auto r = rm::openssh_resolver(dir.path() / "config")("db", "u", 2200)) CHECK((r->hostname == "x" && r->user == "u" && r->port == 2200));
    else MESSAGE("skipped ssh -G: " << r.error().msg);
}

TEST_CASE("known_hosts table") {
    loa::runtime::TempDir dir = std::move(*loa::runtime::TempDir::create());
    keygen(dir.path() / "a");
    keygen(dir.path() / "b");
    const auto a = *rm::PublicKey::from_openssh(slurp(dir.path() / "a.pub")), b = *rm::PublicKey::from_openssh(slurp(dir.path() / "b.pub"));
    CHECK(rm::fingerprint(a).starts_with("SHA256:"));
    CHECK(rm::PublicKey::from_openssh(a.to_openssh()) == a);
    using K = rm::HostKeyStatus::Kind;
    struct Case {
        const char* name;
        std::string file;
        std::string host;
        std::uint16_t port;
        K kind;
    };
    const Case cases[] = {
        {"trusted", "h.example " + a.to_openssh(), "h.example", 22, K::trusted},
        {"port form", "[h]:2222 " + a.to_openssh(), "h", 2222, K::trusted},
        {"wildcard", "*.example,!bad.example " + a.to_openssh(), "x.example", 22, K::trusted},
        {"negated", "*.example,!bad.example " + a.to_openssh(), "bad.example", 22, K::unknown},
        {"unknown", "", "h", 22, K::unknown},
        {"changed", "h " + b.to_openssh(), "h", 22, K::changed},
        {"revoked", "@revoked * " + a.to_openssh() + "\nh " + a.to_openssh(), "h", 22, K::revoked},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            spit(dir.path() / "kh", c.file + "\n");
            auto status = rm::KnownHosts({dir.path() / "kh"}, dir.path() / "kh").check(c.host, c.port, a);
            REQUIRE(status);
            CHECK(status->kind == c.kind);
        }
    }
    SUBCASE("add then trusted, hashed entries too") {
        const rm::KnownHosts kh({dir.path() / "new", dir.path() / "hashed"}, dir.path() / "new");
        REQUIRE(kh.add("h", 2200, a));
        CHECK(kh.check("h", 2200, a)->kind == K::trusted);
        REQUIRE(loa::runtime::run({.program = "ssh-keygen", .args = {"-H", "-f", (dir.path() / "new").string()}})->status.ok());
        CHECK(kh.check("h", 2200, a)->kind == K::trusted);
    }
}

TEST_CASE("paths, edits, prompts and audit") {
    struct Path {
        const char* in;
        const char* out; // empty: refused
    };
    for (const auto& [in, out] : {Path{"/a//b/./c/../d", "/a/b/d"}, Path{"/..", "/"}, Path{"rel", ""}}) {
        auto n = rm::normalize(in);
        CHECK((n ? *n : std::string()) == out);
    }
    CHECK((rm::within("/srv/x", "/srv") && !rm::within("/srvx", "/srv") && rm::within("/any", "/")));
    CHECK(*rm::apply_edit("a b a", "b", "c") == "a c a");
    CHECK_FALSE(rm::apply_edit("a a", "a", "c"));
    CHECK_FALSE(rm::apply_edit("a", "z", "c"));

    rm::PromptQueue q;
    int changes = 0;
    q.on_change([&] { ++changes; });
    std::jthread asker([&] { CHECK(q.approve({"s1", "box", rm::Action::write, "/f", "1 bytes"}, {}).first == rm::Approval::allow_session); });
    while (q.pending().empty()) std::this_thread::yield();
    CHECK_FALSE(q.answer(q.pending()[0].id, true)); // wrong answer type
    CHECK(q.answer(q.pending()[0].id, rm::Approval::allow_session));
    asker.join();
    std::stop_source stop;
    std::jthread giving_up([&] { CHECK_FALSE(q.decide({"box", "h", 22, "ssh-ed25519", "fp", {}}, stop.get_token())); });
    while (q.pending().empty()) std::this_thread::yield();
    stop.request_stop();
    giving_up.join();
    CHECK((q.pending().empty() && changes == 4));
    CHECK(rm::approval_from_answer("nonsense") == std::nullopt);

    auto audit = rm::Audit::open(":memory:");
    REQUIRE(audit);
    const auto t = rm::Time{} + std::chrono::milliseconds(5000);
    for (const auto& [host, action, outcome] : {std::tuple{"a", rm::Action::read, rm::Outcome::ok}, std::tuple{"b", rm::Action::command, rm::Outcome::denied},
                                                std::tuple{"a", rm::Action::write, rm::Outcome::refused}})
        REQUIRE((*audit)->record({0, t, host, "s", action, "/x", outcome, "d"}));
    struct Q {
        const char* name;
        rm::AuditQuery query;
        std::vector<std::int64_t> ids;
    };
    const Q queries[] = {{"all, newest first", {}, {3, 2, 1}},
                         {"by host", {.host = "a"}, {3, 1}},
                         {"by outcome", {.outcome = rm::Outcome::denied}, {2}},
                         {"paging", {.before_id = 3, .limit = 1}, {2}},
                         {"since", {.since = t + std::chrono::seconds(1)}, {}}};
    for (const auto& c : queries) {
        SUBCASE(c.name) {
            std::vector<std::int64_t> ids;
            const auto rows = (*audit)->query(c.query);
            for (const auto& r : *rows) ids.push_back(r.id);
            CHECK(ids == c.ids);
        }
    }
    CHECK((*audit)->query({.limit = 1})->front() == rm::AuditRecord{3, t, "a", "s", rm::Action::write, "/x", rm::Outcome::refused, "d"});
}
