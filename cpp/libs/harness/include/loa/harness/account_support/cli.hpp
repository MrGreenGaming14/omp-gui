#pragma once

// Driving a harness CLI login without a terminal.

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/account.hpp"
#include "loa/harness/account_support/process.hpp"

namespace loa::harness::account_support {

// Spawns `command` and runs it as a `CliLogin`.
class CliLoginCommand final : public loa::contracts::LoginStrategy {
  public:
    CliLoginCommand(std::shared_ptr<const ProcessRunner> runner, CommandSpec command)
        : runner_(std::move(runner)), command_(std::move(command)) {}
    [[nodiscard]] Awaitable<void> run(std::shared_ptr<loa::contracts::LoginChannels> channels) override;

  private:
    std::shared_ptr<const ProcessRunner> runner_;
    CommandSpec command_;
};

// One login kind and the space-separated CLI arguments that start it.
struct CliLoginArgs {
    loa::contracts::LoginKind kind;
    std::string_view args;
};

// A `CliLoginCommand` for `kind`'s row of `table`; an invalid "login kind" error saying
// `refusal` when there is none.
[[nodiscard]] loa::contracts::Result<std::unique_ptr<loa::contracts::LoginStrategy>> cli_login(
    std::shared_ptr<const ProcessRunner> runner, const std::filesystem::path& program, std::span<const CliLoginArgs> table,
    loa::contracts::LoginKind kind, std::string_view refusal);

// A started CLI login: cleaned output lines become `Progress`, the first web URL a `Url` and an
// unterminated line ending in `:`, `?` or `>` a `Prompt`. Run it on a strand shared with the channels.
class CliLogin final : public loa::contracts::LoginStrategy {
  public:
    explicit CliLogin(std::unique_ptr<RunningProcess> process) : process_(std::move(process)) {}
    [[nodiscard]] Awaitable<void> run(std::shared_ptr<loa::contracts::LoginChannels> channels) override;

  private:
    std::unique_ptr<RunningProcess> process_;
};

namespace cli {

// The first `http://` or `https://` URL in `text`, without trailing `.`, `,` or `;`.
[[nodiscard]] std::optional<std::string_view> first_url(std::string_view text);
// Without ANSI escapes, carriage returns and control characters, trimmed.
[[nodiscard]] std::string clean(std::string_view text);

struct Text {
    std::string text;
    friend bool operator==(const Text&, const Text&) = default;
};
struct Prompt {
    std::string message;
    friend bool operator==(const Prompt&, const Prompt&) = default;
};
using Line = std::variant<Text, Prompt>;

// Cleaned output lines; an unterminated last line that ends like a question is a prompt.
class LineSplitter {
  public:
    [[nodiscard]] std::vector<Line> push(std::string_view chunk);
    [[nodiscard]] std::vector<Line> finish();

  private:
    std::string partial_;
};

} // namespace cli

} // namespace loa::harness::account_support
