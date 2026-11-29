#pragma once

// Private: what harness accounts share — CLI runs and logins without a terminal, the platform URL
// opener, and string-setting edits of JSON/TOML config documents that keep the rest of the file.

#include <filesystem>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/account.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/settings/app/toml.hpp"

namespace loa::harness::account {

// Runs `program args` to completion (stdin closed, 30 s limit).
[[nodiscard]] Result<runtime::ProcOutput> run_cli(const std::filesystem::path& program, std::vector<std::string> args,
                                                  std::vector<std::pair<std::string, std::string>> env = {});

// Opens a web URL with the platform opener (`xdg-open`, `open`, `rundll32`) without a shell.
[[nodiscard]] Result<> open_url(std::string_view url);

// Not empty and free of whitespace and control characters.
[[nodiscard]] Result<> validate_model_name(std::string_view field, std::string_view name);

// One login kind and the space-separated CLI arguments that start it.
struct CliLoginArgs {
    contracts::LoginKind kind;
    std::string_view args;
};
// Runs `kind`'s row of `table` as a CLI login: cleaned output lines become `Progress`, the first
// web URL a `Url`, an unterminated line ending in `:`, `?` or `>` a `Prompt`; submitted input goes
// to stdin; `CancelLogin` kills it. `invalid_argument` saying `refusal` when `kind` has no row.
Result<> cli_login(const std::filesystem::path& program, std::span<const CliLoginArgs> table, contracts::LoginKind kind,
                   std::string_view refusal, contracts::LoginChannel& channel);

namespace cli {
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
class LineSplitter {
  public:
    [[nodiscard]] std::vector<Line> push(std::string_view chunk);
    [[nodiscard]] std::vector<Line> finish();

  private:
    std::string partial_;
};
} // namespace cli

using KeyPath = std::span<const std::string_view>;

// Key order is kept; renders as two-space pretty JSON with a trailing newline.
class JsonDoc {
  public:
    [[nodiscard]] static Result<JsonDoc> parse(std::string_view text, std::string_view what);
    [[nodiscard]] std::optional<std::string> get(KeyPath path) const;
    [[nodiscard]] std::optional<std::string> get(std::initializer_list<std::string_view> p) const { return get(KeyPath(p.begin(), p.size())); }
    // Creates parents; `nullopt` removes the key; a non-object parent is `unsupported`.
    [[nodiscard]] Result<> set(KeyPath path, std::optional<std::string_view> value);
    [[nodiscard]] Result<> set(std::initializer_list<std::string_view> p, std::optional<std::string_view> v) {
        return set(KeyPath(p.begin(), p.size()), v);
    }
    [[nodiscard]] std::string render() const;
    [[nodiscard]] const runtime::json::Object& root() const noexcept { return root_; }

  private:
    JsonDoc(runtime::json::Object root, std::string what) : root_(std::move(root)), what_(std::move(what)) {}
    runtime::json::Object root_;
    std::string what_;
};

// Edited in place: untouched lines stay byte-identical and a replaced value keeps its decoration.
class TomlDoc {
  public:
    [[nodiscard]] static Result<TomlDoc> parse(std::string_view text, std::string_view what);
    [[nodiscard]] std::optional<std::string> get(KeyPath path) const;
    [[nodiscard]] std::optional<std::string> get(std::initializer_list<std::string_view> p) const { return get(KeyPath(p.begin(), p.size())); }
    [[nodiscard]] Result<> set(KeyPath path, std::optional<std::string_view> value);
    [[nodiscard]] Result<> set(std::initializer_list<std::string_view> p, std::optional<std::string_view> v) {
        return set(KeyPath(p.begin(), p.size()), v);
    }
    [[nodiscard]] std::string render() const { return text_; }

  private:
    TomlDoc(std::string text, std::string what, settings::app::toml::Table table)
        : text_(std::move(text)), what_(std::move(what)), table_(std::move(table)) {}
    std::string text_;
    std::string what_;
    settings::app::toml::Table table_;
};

// The file's text, empty when missing; `write_text` replaces it atomically.
[[nodiscard]] Result<std::string> read_text(const std::filesystem::path& path);
[[nodiscard]] Result<> write_text(const std::filesystem::path& path, std::string_view text);

// Loads `path` as `D`, applies `edit` and saves it atomically when the rendering changed.
template <typename D, typename F>
[[nodiscard]] Result<> edit_path(const std::filesystem::path& path, F&& edit) {
    auto text = read_text(path);
    if (!text) return std::unexpected(text.error());
    auto doc = D::parse(*text, path.string());
    if (!doc) return std::unexpected(doc.error());
    const std::string before = doc->render();
    if (auto edited = std::forward<F>(edit)(*doc); !edited) return edited;
    const std::string after = doc->render();
    if (before == after) return {};
    if (auto check = D::parse(after, path.string()); !check) return std::unexpected(check.error());
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    return write_text(path, after);
}

} // namespace loa::harness::account
