#include "loa/harness/codex/account.hpp"

#include <asio.hpp>

#include <algorithm>
#include <array>
#include <utility>

#include "loa/harness/account_support/account_support.hpp"
#include "loa/harness/account_support/cli.hpp"
#include "loa/harness/account_support/configdoc.hpp"
#include "loa/harness/registry/registry.hpp"
#include "../kit/try.hpp"

namespace loa::harness::codex {
namespace {

using loa::contracts::CommandSpec;
using loa::contracts::SignInMethod;
using loa::contracts::SignInState;
using loa::settings::models::Error;
using loa::settings::models::Result;
using account_support::account_error;
using account_support::TomlDoc;

constexpr std::array<std::string_view, 6> effort_names{"none", "minimal", "low", "medium", "high", "xhigh"};

bool contains_ascii_insensitive(std::string_view text, std::string_view needle) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; };
    return !std::ranges::search(text, needle, [&](char a, char b) { return lower(a) == lower(b); }).empty();
}

SignInState status(std::optional<int> code, std::string_view text) {
    if (code == 1) return loa::contracts::SignedOut{};
    if (code != 0) return loa::contracts::SignInUnknown{"codex login status did not complete successfully"};
    SignInMethod method;
    if (contains_ascii_insensitive(text, "chatgpt")) method.kind = SignInMethod::Kind::Subscription;
    else if (contains_ascii_insensitive(text, "api key")) method.kind = SignInMethod::Kind::ApiKey;
    else method.other = "unknown";
    return loa::contracts::SignedIn{std::move(method)};
}

Result<> edit(const std::filesystem::path& path, std::string_view key, std::optional<std::string_view> setting) {
    return account_support::edit_path<TomlDoc>(path, [key, setting](TomlDoc& doc) { return doc.set({key}, setting); });
}

} // namespace

std::optional<ReasoningEffort> parse_reasoning_effort(std::string_view value) {
    auto it = std::ranges::find(effort_names, value);
    if (it == effort_names.end()) return std::nullopt;
    return static_cast<ReasoningEffort>(it - effort_names.begin());
}

std::string_view reasoning_effort_name(ReasoningEffort effort) { return effort_names[static_cast<std::size_t>(effort)]; }

Codex::Codex(std::filesystem::path program, std::shared_ptr<const account_support::ProcessRunner> runner)
    : Codex(std::move(program), registry::config_dir("CODEX_HOME", ".codex") / "config.toml", std::move(runner)) {}

loa::contracts::Awaitable<SignInState> Codex::sign_in_state() const {
    auto output = co_await runner_->output(CommandSpec::make(program_, {"login", "status"}));
    if (output) co_return status(output->code, output->out);
    if (output.error().kind == Error::Kind::Process) co_return loa::contracts::SignInUnknown{"codex login status could not run"};
    co_return loa::contracts::SignInUnknown{output.error().to_string()};
}

loa::contracts::Result<std::unique_ptr<loa::contracts::LoginStrategy>> Codex::login(loa::contracts::LoginKind kind) const {
    using loa::contracts::LoginKind;
    static constexpr std::array<account_support::CliLoginArgs, 2> table{{{LoginKind::Browser, "login"},
                                                                         {LoginKind::DeviceCode, "login --device-auth"}}};
    return account_support::cli_login(runner_, program_, table, kind, "Codex supports browser and device-code login");
}

std::optional<CommandSpec> Codex::logout_command() const { return CommandSpec::make(program_, {"logout"}); }
std::span<const std::string_view> Codex::efforts() const { return effort_names; }

Result<CodexModelSettings> Codex::read_model_settings() const {
    LOA_BIND(loaded, loa::settings::models::load_snapshot(config_path_));
    LOA_BIND(doc, TomlDoc::parse(loaded->second ? std::string_view(*loaded->second) : std::string_view{}, config_path_.string()));
    return CodexModelSettings{doc->get({"model"}), doc->get({"model_reasoning_effort"}).and_then(parse_reasoning_effort)};
}

Result<> Codex::set_model(std::optional<std::string_view> model) const {
    if (model) LOA_CHECK(account_support::validate_model_name("model", *model));
    return edit(config_path_, "model", model);
}

Result<> Codex::set_reasoning_effort(std::optional<ReasoningEffort> effort) const {
    return edit(config_path_, "model_reasoning_effort", effort.transform(reasoning_effort_name));
}

loa::contracts::Result<loa::contracts::ModelSettings> Codex::read_model() const {
    LOA_BIND_AS(settings, account_error, read_model_settings());
    return loa::contracts::ModelSettings{std::move(settings->model),
                                         settings->reasoning_effort.transform([](ReasoningEffort value) {
                                             return std::string(reasoning_effort_name(value));
                                         })};
}

loa::contracts::Result<> Codex::write_model(const loa::contracts::ModelSettings& settings) const {
    std::optional<ReasoningEffort> effort;
    if (settings.effort) {
        effort = parse_reasoning_effort(*settings.effort);
        if (!effort) return std::unexpected(account_error(Error::invalid("model_reasoning_effort", "unknown effort")));
    }
    LOA_BIND_AS(before, account_error, read_model_settings());
    if (before->model != settings.model)
        LOA_CHECK_AS(account_error, set_model(settings.model ? std::optional<std::string_view>(*settings.model) : std::nullopt));
    if (before->reasoning_effort != effort) LOA_CHECK_AS(account_error, set_reasoning_effort(effort));
    return {};
}

} // namespace loa::harness::codex
