// Port of crates/loa-harness/tests/models_service.rs: the models service over the real
// harness accounts: omp's account on a fake omp RPC, a scripted `claude`, a missing `codex`
// and a temp agent dir: provider rows, logins, sign outs and the other harnesses' model
// settings.

#include <doctest/doctest.h>

#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>

#include "loa/contracts/login_channels.hpp"
#include "loa/harness/account_support/process.hpp"
#include "loa/harness/claude/account.hpp"
#include "loa/harness/codex/account.hpp"
#include "loa/harness/omp/account.hpp"
#include "loa/models/login_updates.hpp"
#include "loa/models/service.hpp"
#include "loa/models/testing.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/tempfile.hpp"

using namespace loa::models;
using namespace loa::models::testing;
namespace rpc = loa::settings::models::rpc;
namespace contracts = loa::contracts;
namespace login = loa::contracts::login;
using loa::harness::account_support::AsioProcessRunner;

namespace {

template <typename T>
T run(contracts::Awaitable<T> task) {
    asio::io_context io;
    auto future = asio::co_spawn(io, std::move(task), asio::use_future);
    io.run();
    return future.get();
}

std::string read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

void write(const std::filesystem::path& path, std::string_view text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

// Accepts every file.
class Validator final : public SettingsValidator {
  public:
    contracts::Awaitable<loa::settings::models::Result<>> check_config(
        std::string, std::vector<std::pair<std::string, loa::runtime::json::Value>>) const override {
        co_return loa::settings::models::Result<>{};
    }
    contracts::Awaitable<loa::settings::models::Result<>> check_models(std::string) const override {
        co_return loa::settings::models::Result<>{};
    }
};

class Opener final : public contracts::UrlOpener {
  public:
    std::expected<void, std::string> open_url(std::string_view url) const override {
        std::scoped_lock lock(mutex);
        opened.emplace_back(url);
        return {};
    }
    mutable std::mutex mutex;
    mutable std::vector<std::string> opened;
};

class Env final : public EnvironmentPresence {
  public:
    bool contains(std::string_view name) const override { return name == "GW_KEY" || name == "OPENAI_API_KEY"; }
};

// A `claude` that is signed out until its login (URL, pasted code) ran, and again after its
// logout; with an `api-key` file it still reports a sign in through the key.
constexpr std::string_view CLAUDE = R"(#!/bin/sh
dir='@DIR@'
if [ "$1 $2" = "auth status" ]; then
  if [ -f "$dir/signed-in" ]; then echo '{"loggedIn":true,"authMethod":"claude.ai"}'; exit 0; fi
  if [ -f "$dir/api-key" ]; then echo '{"loggedIn":true,"authMethod":"api_key"}'; exit 0; fi
  echo '{"loggedIn":false}'; exit 1
fi
if [ "$1 $2" = "auth logout" ]; then
  rm -f "$dir/signed-in"
  echo "Successfully logged out"
  exit 0
fi
if [ "$1 $2" = "auth login" ]; then
  echo "Opening https://claude.example/oauth?state=1 in your browser"
  printf 'Paste code here: '
  read code
  touch "$dir/signed-in"
  echo "Login successful for $code"
  exit 0
fi
exit 64
)";

struct Fixture {
    loa::runtime::TempDir dir;
    std::shared_ptr<FakeOmp> rpc;
    std::shared_ptr<Opener> opener;
    Backend backend;
};

std::shared_ptr<FakeOmp> omp_rpc(LoginScript script) {
    auto fake = std::make_shared<FakeOmp>();
    fake->providers = {{"google-antigravity", "Antigravity", false, false},
                       {"anthropic", "Anthropic (Claude Pro/Max)", true, true},
                       {"openai-codex", "ChatGPT Plus/Pro (Codex Subscription)", true, false}};
    const auto model = [](std::string provider, std::string id) {
        rpc::ModelInfo m;
        m.name = id;
        for (auto& c : m.name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        m.id = std::move(id);
        m.provider = std::move(provider);
        return m;
    };
    fake->models = {model("anthropic", "claude-x"), model("openai-codex", "gpt-y")};
    fake->login_frames = {
        rpc::OpenUrl{"u1", "https://auth.openai.example/authorize", "http://127.0.0.1:1455/l", "Sign in with ChatGPT"},
        rpc::Input{"u2", "Paste the redirect URL", std::nullopt, std::nullopt},
    };
    fake->script = std::move(script);
    return fake;
}

Fixture fixture(std::shared_ptr<FakeOmp> fake, std::string_view config, std::string_view models) {
    auto dir = loa::runtime::TempDir::create().value();
    const auto path = [&](std::string_view name) { return dir.path() / name; };
    write(path("config.yml"), config);
    write(path("models.yml"), models);
    std::string script(CLAUDE);
    script.replace(script.find("@DIR@"), 5, dir.path().string());
    REQUIRE(loa::runtime::exec::write_executable(path("claude"), script));
    auto opener = std::make_shared<Opener>();
    auto runner = std::make_shared<AsioProcessRunner>();
    auto claude = std::make_shared<loa::harness::claude::ClaudeCode>(loa::runtime::exec::resolve(path("claude")),
                                                                     path("claude-settings.json"), runner);
    auto codex = std::make_shared<loa::harness::codex::Codex>(path("no-codex-here"), path("config.toml"), runner);
    auto omp = std::make_shared<loa::harness::omp::OmpAccount>(fake, opener, loa::harness::omp::OmpLaunch{});
    Backend backend(Parts{fake, omp, OmpFiles{dir.path()}, std::make_shared<Validator>(), opener, {claude, codex},
                          std::make_shared<Env>()});
    return Fixture{std::move(dir), std::move(fake), std::move(opener), std::move(backend)};
}

// Runs `key`'s login to its end, answering each prompt with `answer` and cancelling at
// the URL when `cancel`; returns every update.
std::vector<LoginUpdate> do_login(const Fixture& f, const ProviderKey& key, std::string answer, bool cancel) {
    asio::io_context io;
    auto done = asio::co_spawn(
        io,
        [&]() -> contracts::Awaitable<std::vector<LoginUpdate>> {
            auto updates = f.backend.login(io.get_executor(), key);
            std::vector<LoginUpdate> seen;
            for (;;) {
                auto [ec, update] = co_await updates->channel.async_receive(asio::as_tuple(asio::use_awaitable));
                if (ec) break;
                if (std::holds_alternative<login::Url>(update) && cancel) f.backend.cancel(key);
                if (std::holds_alternative<login::Prompt>(update)) f.backend.submit_input(key, answer);
                seen.push_back(std::move(update));
            }
            co_return seen;
        },
        asio::use_future);
    // Until the updates end: a hanging omp RPC login (Rust drops its task) never finishes.
    while (done.wait_for(std::chrono::seconds(0)) != std::future_status::ready) io.run_one();
    return done.get();
}

Auth auth_of(const std::vector<ProviderEntry>& rows, const ProviderKey& key) {
    for (const auto& row : rows)
        if (row.key == key) return row.auth;
    FAIL("no row " << key.harness << "/" << key.provider);
    return {};
}

} // namespace

TEST_CASE("models service: providers list omp logins, API keys and other harnesses") {
    auto f = fixture(omp_rpc(script::AwaitResponse{}), "", "providers:\n  gw:\n    baseUrl: https://gw.example/v1\n    apiKey: GW_KEY\n");
    const auto rows = run(f.backend.providers());
    std::vector<std::tuple<std::string, std::string, std::string>> summary;
    for (const auto& r : rows) {
        std::string state;
        if (const auto* l = std::get_if<auth::Login>(&r.auth)) state = l->signed_in ? "signed in" : "signed out";
        else if (const auto* k = std::get_if<auth::ApiKey>(&r.auth)) state = k->configured_via ? "key set" : "no key";
        else state = "unavailable";
        summary.emplace_back(r.harness_name, r.key.provider, state);
    }
    const decltype(summary) want = {{"omp", "anthropic", "signed in"},
                                    {"omp", "openai-codex", "signed out"},
                                    {"omp", "google-antigravity", "unavailable"},
                                    {"omp API keys", "gw", "key set"},
                                    {"omp API keys", "openai", "key set"},
                                    {"Claude Code", "claude-code", "signed out"},
                                    {"Codex", "codex", "unavailable"}};
    CHECK(summary == want);
    REQUIRE(rows.size() == 7);
    const auto* key = std::get_if<auth::ApiKey>(&rows[3].auth);
    REQUIRE(key);
    // The key's source by name, never its value.
    CHECK(key->configured_via == std::optional<std::string>("GW_KEY (models.yml)"));
    CHECK_MESSAGE(key->instructions.find("GW_KEY") != std::string::npos, key->instructions);
    const auto* codex = std::get_if<auth::Unavailable>(&rows[6].auth);
    REQUIRE(codex);
    CHECK_MESSAGE(codex->reason.find("codex") != std::string::npos, codex->reason);
}

TEST_CASE("models service: logins relay URLs, prompts and cancellation") {
    auto f = fixture(omp_rpc(script::AwaitResponse{}), "", "");
    (void)run(f.backend.providers());
    const ProviderKey omp{std::string(OMP), "openai-codex"};
    const std::vector<LoginUpdate> want = {
        login::Url{"https://auth.openai.example/authorize", "http://127.0.0.1:1455/l", "Sign in with ChatGPT"},
        login::Prompt{"Paste the redirect URL", std::nullopt}, login::Succeeded{std::nullopt}};
    CHECK(do_login(f, omp, "http://127.0.0.1:1455/cb?code=7", false) == want);
    CHECK(f.opener->opened == std::vector<std::string>{"https://auth.openai.example/authorize"});
    CHECK(f.rpc->responses() == std::vector<rpc::UiResponse>{rpc::UiValue{"u2", "http://127.0.0.1:1455/cb?code=7"}});

    const ProviderKey claude{"claude-code", "claude-code"};
    const std::vector<LoginUpdate> cli = {login::Url{"https://claude.example/oauth?state=1", std::nullopt, std::nullopt},
                                          login::Prompt{"Paste code here:", std::nullopt},
                                          login::Progress{"Login successful for abc"}, login::Succeeded{std::nullopt}};
    CHECK(do_login(f, claude, "abc", false) == cli);
    // The CLI's sign in is read again.
    CHECK(auth_of(run(f.backend.providers()), claude) == Auth(auth::Login{true, std::nullopt}));

    auto hanging = fixture(omp_rpc(script::Hang{}), "", "");
    (void)run(hanging.backend.providers());
    for (const auto& u : do_login(hanging, omp, "", true)) {
        CHECK_FALSE(std::holds_alternative<login::Succeeded>(u));
        CHECK_FALSE(std::holds_alternative<login::Failed>(u));
    }
}

TEST_CASE("models service: signing out of another harness runs its logout command") {
    auto f = fixture(omp_rpc(script::Hang{}), "", "");
    const ProviderKey claude{"claude-code", "claude-code"};
    const auto signed_in = [&](std::string_view name) { write(f.dir.path() / name, ""); };
    signed_in("signed-in");
    CHECK(run(f.backend.credentials(claude)).value() ==
          std::vector<Credential>{{std::nullopt, "Claude Code", "Runs `claude auth logout`", true}});
    CHECK(run(f.backend.sign_out(claude, std::nullopt)) == std::expected<std::optional<std::string>, std::string>{});
    // The CLI's sign in is read again.
    CHECK(auth_of(run(f.backend.providers()), claude) == Auth(auth::Login{false, std::nullopt}));

    signed_in("signed-in");
    signed_in("api-key");
    // What still signs in is reported.
    CHECK(run(f.backend.sign_out(claude, std::nullopt)).value() == std::optional<std::string>("an API key"));
    CHECK(run(f.backend.sign_out(claude, 1)).error() == "claude-code has no such stored sign in");

    const auto codex = run(f.backend.sign_out(ProviderKey{"codex", "codex"}, std::nullopt));
    REQUIRE_FALSE(codex);
    CHECK_MESSAGE(codex.error().starts_with("`no-codex-here logout` failed"), codex.error());
}

TEST_CASE("models service: settings edit the other harnesses' own configs") {
    auto f = fixture(omp_rpc(script::Hang{}), "", "");
    write(f.dir.path() / "config.toml", "# codex\nmodel = \"gpt-5\"\n");
    auto settings = run(f.backend.load_settings()).value().settings;
    REQUIRE(settings.harnesses.size() == 2);
    CHECK(settings.harnesses[0].name == "Claude Code");
    CHECK(settings.harnesses[0].model == "");
    CHECK(settings.harnesses[1].name == "Codex");
    CHECK(settings.harnesses[1].model == "gpt-5");
    settings.harnesses[0].model = "opus";
    settings.harnesses[0].effort = "high";
    settings.harnesses[1].effort = "xhigh";
    auto saved = run(f.backend.save_settings(settings));
    REQUIRE(saved);
    CHECK(saved->harnesses[0].model == "opus");
    CHECK(saved->harnesses[0].effort == "high");
    CHECK(saved->harnesses[1].effort == "xhigh");
    CHECK(read(f.dir.path() / "config.toml") == "# codex\nmodel = \"gpt-5\"\nmodel_reasoning_effort = \"xhigh\"\n");
    const auto claude = read(f.dir.path() / "claude-settings.json");
    CHECK_MESSAGE(claude.find("\"model\": \"opus\"") != std::string::npos, claude);
    auto bad = *saved;
    bad.harnesses[1].model = "gpt 6";
    const auto refused = run(f.backend.save_settings(bad));
    REQUIRE_FALSE(refused);
    CHECK(refused.error()[0].location == "Codex");
}
