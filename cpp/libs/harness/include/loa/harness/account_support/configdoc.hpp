#pragma once

// String-setting edits of harness configuration documents.

#include <filesystem>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "loa/runtime/fs.hpp"
#include "loa/runtime/json.hpp"
#include "loa/settings/app/toml.hpp"
#include "loa/settings/models/error.hpp"

namespace loa::harness::account_support {

using loa::settings::models::Error;
using loa::settings::models::Result;

using KeyPath = std::span<const std::string_view>;

// `get` is the string at a key path (`nullopt` when missing or not a string). `set` creates
// parents; `nullopt` removes the key (missing parents are left alone); a parent that is not an
// object/table is `Error::Kind::Unsupported`.
template <typename D> struct PathAccess {
    [[nodiscard]] std::optional<std::string> get(std::initializer_list<std::string_view> path) const {
        return static_cast<const D&>(*this).get(KeyPath(path.begin(), path.size()));
    }
    [[nodiscard]] Result<> set(std::initializer_list<std::string_view> path, std::optional<std::string_view> value) {
        return static_cast<D&>(*this).set(KeyPath(path.begin(), path.size()), value);
    }
};

// Key order is kept; renders as two-space pretty JSON with a trailing newline. Empty text is an
// empty object; a root that is not an object is unsupported.
class JsonDoc final : public PathAccess<JsonDoc> {
  public:
    [[nodiscard]] static Result<JsonDoc> parse(std::string_view text, std::string_view what);
    using PathAccess::get;
    using PathAccess::set;
    [[nodiscard]] std::optional<std::string> get(KeyPath path) const;
    [[nodiscard]] Result<> set(KeyPath path, std::optional<std::string_view> value);
    [[nodiscard]] std::string render() const;
    [[nodiscard]] const loa::runtime::json::Object& root() const noexcept { return root_; }

  private:
    JsonDoc(loa::runtime::json::Object root, std::string what) : root_(std::move(root)), what_(std::move(what)) {}
    loa::runtime::json::Object root_;
    std::string what_;
};

// Edited in place like `toml_edit`: untouched lines stay byte-identical and the decoration of a
// replaced value is kept. Keys inside inline tables or tables defined only by dotted keys are
// `Error::Kind::Unsupported`.
class TomlDoc final : public PathAccess<TomlDoc> {
  public:
    [[nodiscard]] static Result<TomlDoc> parse(std::string_view text, std::string_view what);
    using PathAccess::get;
    using PathAccess::set;
    [[nodiscard]] std::optional<std::string> get(KeyPath path) const;
    [[nodiscard]] Result<> set(KeyPath path, std::optional<std::string_view> value);
    [[nodiscard]] std::string render() const { return text_; }

  private:
    TomlDoc(std::string text, std::string what, loa::settings::app::toml::Table table)
        : text_(std::move(text)), what_(std::move(what)), table_(std::move(table)) {}
    std::string text_;
    std::string what_;
    loa::settings::app::toml::Table table_;
};

// Parses `text` (the contents of `snapshot`'s file) as `D`, applies `edit`, re-checks the
// rendering and saves it through `snapshot` when it changed. Returns whether it changed.
template <typename D, typename F>
[[nodiscard]] Result<bool> edit_file(loa::runtime::fs::Snapshot& snapshot, std::string_view text, F&& edit) {
    const std::string what = snapshot.path().string();
    auto doc = D::parse(text, what);
    if (!doc) return std::unexpected(std::move(doc.error()));
    const std::string before = doc->render();
    if (Result<> edited = std::forward<F>(edit)(*doc); !edited) return std::unexpected(std::move(edited.error()));
    const std::string after = doc->render();
    if (before == after) return false;
    if (auto check = D::parse(after, what); !check) return std::unexpected(std::move(check.error()));
    if (auto saved = loa::settings::models::save_snapshot(snapshot, after); !saved) return std::unexpected(std::move(saved.error()));
    return true;
}

// Loads `path` and edits it as `D` through `edit_file`.
template <typename D, typename F>
[[nodiscard]] Result<> edit_path(const std::filesystem::path& path, F&& edit) {
    auto loaded = loa::settings::models::load_snapshot(path);
    if (!loaded) return std::unexpected(std::move(loaded.error()));
    auto& [snapshot, text] = *loaded;
    auto edited = edit_file<D>(snapshot, text ? std::string_view(*text) : std::string_view{}, std::forward<F>(edit));
    if (!edited) return std::unexpected(std::move(edited.error()));
    return {};
}

} // namespace loa::harness::account_support
