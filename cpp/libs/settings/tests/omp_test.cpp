#include <doctest/doctest.h>

#include "loa/settings/models.hpp"
#include "support.hpp"

using namespace loa::settings;
using namespace loa::settings::omp;

TEST_CASE("selectors") {
    struct Case {
        const char* text;
        bool ok;
        std::string round_trip;
    };
    const Case cases[] = {
        {"anthropic/claude-opus-4-5:high", true, "anthropic/claude-opus-4-5:high"},
        {" @smol ", true, "@smol"},
        {"model:weird", true, "model:weird"},
        {"a b", false, ""},
        {"@bad role", false, ""},
        {"", false, ""},
    };
    for (const auto& c : cases) {
        SUBCASE(c.text) {
            auto s = Selector::parse(c.text);
            REQUIRE(bool(s) == c.ok);
            if (s) CHECK(s->to_string() == c.round_trip);
        }
    }
    CHECK(ModelRef::parse("a/b/c")->id == "b/c");
    CHECK_FALSE(ModelRef::parse("/x"));
    CHECK(pattern_matches("claude-*", "anthropic", "claude-3"));
    CHECK(pattern_matches("anthropic/*", "anthropic", "x"));
    CHECK_FALSE(pattern_matches("openai/*", "anthropic", "x"));
}

TEST_CASE("config.yml editor") {
    TempDir dir;
    auto path = dir.write("config.yml", "# mine\nmodelRoles:\n  default: a/b,c/d:high\nenabledModels:\n  - x/*\n  - path: /w\n    models: [y/z]\n");
    auto config = OmpConfig::load(path).value();
    auto roles = config.model_roles().value();
    REQUIRE(roles.size() == 1);
    CHECK(roles[0].candidates.size() == 2);
    CHECK(config.scoped_list(ScopedList::EnabledModels).size() == 2);
    const std::vector<Selector> smol = {Selector::parse("@default").value()};
    REQUIRE(config.set_model_role("smol", smol));
    CHECK_FALSE(config.set_model_role("image", std::vector{Selector::parse("a/b:high").value()}));
    REQUIRE(config.set_fallback_chain(ChainKey::parse("openai/*").value(), smol));
    REQUIRE(config.set_provider_order(std::vector<std::string>{"openai", "anthropic"}));
    CHECK_FALSE(config.set_provider_order(std::vector<std::string>{"a", "a"}));
    CHECK(config.fallback_chains().value()[0].key.kind == ChainKey::Kind::Provider);

    std::vector<std::pair<std::string, json::Value>> asked;
    Validator ok{[&](std::string, auto expected) { return asked = std::move(expected), loa::Result<>{}; }, {}};
    REQUIRE(config.validate(ok));
    CHECK(asked.size() == 3); // modelRoles, retry.fallbackChains, modelProviderOrder
    REQUIRE(config.save());
    CHECK(dir.read("config.yml").starts_with("# mine\nmodelRoles:\n  default: a/b,c/d:high\n  smol: \"@default\"\n"));

    auto stale = OmpConfig::load(path).value();
    dir.write("config.yml", "modelRoles: {}\n");
    REQUIRE(stale.clear_model_role("smol"));
    CHECK(stale.save().error().code == loa::Errc::conflict);
}

TEST_CASE("models.yml editor and credential sources") {
    TempDir dir;
    auto path = dir.write("models.yml", "providers:\n  local:\n    baseUrl: http://h\n    apiKey: '!op read x'\n    headers: {A: b}\n");
    auto models = ModelsYml::load(path).value();
    CHECK(models.provider("local")->api_key == KeyKind::Command);
    CHECK(credential_source(models, "local", {}).kind == KeySource::Kind::SecretCommand);
    std::array<std::string_view, 1> env = {"OPENAI_API_KEY"};
    CHECK(credential_source(models, "openai", env, [](std::string_view) { return true; }).name == "OPENAI_API_KEY");
    CHECK(builtin_environment_names("moonshot").size() == 2);
    CHECK(key_instructions("x", {}, {}).find("Never paste a key") != std::string::npos);

    REQUIRE(models.set_custom_provider({.id = "local", .base_url = "http://h2", .api = "openai-completions", .api_key = "MY_KEY",
                                        .models = {CustomModel{.id = "m", .context_window = 1000, .cost = ModelCost{1, 2.5, 0, 0}}}}));
    CHECK_FALSE(models.set_custom_provider({.id = "bad id"}));
    CHECK_FALSE(models.set_custom_provider({.id = "x", .api_key = "sk-literal"}));
    REQUIRE(models.set_override("openai", "gpt-5", OverrideKey::ContextWindow, std::uint64_t{400000}));
    CHECK_FALSE(models.set_override("openai", "gpt-5", OverrideKey::Input, std::vector{Modality::Image}));
    auto local = models.provider("local").value();
    CHECK(local.api_key_env == "MY_KEY");
    CHECK(local.models.at(0).cost->output == 2.5);
    CHECK(models.text().find("headers: {A: b}") != std::string::npos);
    CHECK(models.provider("openai")->overrides.at(0).second.context_window == 400000);
    CHECK(models.clear_override("openai", "gpt-5", OverrideKey::ContextWindow).value());
    CHECK_FALSE(models.provider("openai")); // pruned
}

TEST_CASE("omp RPC frames") {
    auto info = from_json<ModelInfo>(json::parse(R"({"id":"m","name":"M","provider":"p","cost":{"input":1},"x":7})").value()).value();
    CHECK(info.selector() == "p/m");
    CHECK(info.extra.size() == 1);
    CHECK(from_json<ModelInfo>(to_json(info)).value() == info);
    CHECK_FALSE(from_json<LoginProvider>(json::parse(R"({"id":"a"})").value()));
    auto ui = login_ui_request(json::parse(R"({"method":"input","id":"1","title":"code"})").value()).value();
    CHECK(std::get<Input>(ui).title == "code");
    CHECK(login_ui_request(to_json(ui)).value() == ui);
    CHECK_FALSE(login_ui_request(json::parse(R"({"method":"zzz","id":"1"})").value()));
    CHECK(ui_response(to_json(UiResponse{"1", std::nullopt})).value() == UiResponse{"1", std::nullopt});
    CHECK(ui_response(to_json(UiResponse{"1", "v"})).value().value == "v");
}

TEST_CASE("agent files") {
    TempDir dir;
    const std::string text = "---\r\nname: rev\r\ndescription: Reviews # keep\r\ntools: [read]\r\n---\r\nBody\r\n";
    auto agent = Agent::parse(text).value();
    CHECK(agent.to_text() == text);
    CHECK(agent.tools()->at(0) == "read");
    REQUIRE(agent.set("model", std::vector<std::string>{"a/b"}));
    CHECK(agent.to_text().find("model: a/b\r\n") != std::string::npos);
    CHECK(validate_agent(agent, std::vector<std::string>{"bash"}, {}) == std::vector<FieldError>{{"tools", "unknown tool 'read'"}});
    CHECK_FALSE(Agent::parse("no front"));

    auto created = Agent::create("helper", "Helps").value();
    auto written = write_agent(dir.path / "agents", created, false).value();
    CHECK(write_agent(dir.path / "agents", created, false).error().code == loa::Errc::already_exists);
    auto disabled = set_agent_enabled(written, false).value();
    dir.write("agents/broken.md", "nope");
    auto listed = list_agents(dir.path, std::nullopt);
    REQUIRE(listed.files.size() == 1);
    CHECK_FALSE(listed.files[0].enabled);
    CHECK(listed.broken.size() == 1);
    REQUIRE(remove_agent(disabled));
}

TEST_CASE("models screen reads and applies a diff") {
    TempDir dir;
    auto cfg_path = dir.write("config.yml", "modelRoles:\n  default: a/one\nretry:\n  fallbackChains:\n    default: [b/two]\n");
    auto yml_path = dir.write("models.yml", "providers:\n  a:\n    modelOverrides:\n      one: {name: One}\n");
    auto config = OmpConfig::load(cfg_path).value();
    auto models = ModelsYml::load(yml_path).value();
    std::vector<ModelInfo> available = {{.id = "one", .provider = "a"}, {.id = "two", .provider = "b"}};
    auto before = read_settings(config, models, available, {{"a", "Alpha"}}).value();
    CHECK(before.roles == std::vector<RoleChain>{{"default", {"a/one", "b/two"}}});
    CHECK(before.providers.at(0).name == "Alpha");
    CHECK(before.overrides.at(0).fields.at(0).key == "name");

    auto after = before;
    after.roles[0].chain = {"b/two"};
    after.models[1].enabled = false;
    after.providers[1].enabled = false;
    after.overrides[0].fields = {{"maxTokens", FieldValue{std::int64_t{10}}}};
    after.custom_providers.push_back({.id = "mine", .base_url = "https://m", .api_key_env = "MINE_KEY", .models = {"m1"}});
    auto edited = apply_settings(config, models, before, after);
    REQUIRE(edited);
    CHECK(*edited == Edited{true, true});
    auto reread = read_settings(config, models, available, {}).value();
    CHECK(reread.roles == std::vector<RoleChain>{{"default", {"b/two"}}});
    CHECK(reread.models == std::vector<ModelToggle>{{"a/one", true}, {"b/two", false}});
    CHECK_FALSE(reread.providers[1].enabled);
    CHECK(reread.custom_providers.at(0).api_key_env == "MINE_KEY");

    auto broken = reread;
    for (auto& m : broken.models) m.enabled = false;
    broken.overrides.push_back({"noslash", {}});
    CHECK(apply_settings(config, models, reread, broken).error().size() == 2);
}
