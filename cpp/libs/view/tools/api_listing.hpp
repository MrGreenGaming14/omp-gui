#pragma once

// The public API snapshot of `loa::view`: lists the public declarations of
// `include/loa/view/*.hpp` and compares the listing with `api.txt`, whose first line is
// `version = <loa::view::VERSION>`. A changed listing needs a bump (major for removed or changed
// lines, minor for additions only) and `UPDATE_VIEW_API=1 ctest -R loa_view_api` to rewrite it.
//
// Listing: one sorted line per declaration, `<enclosing scopes> › <declaration>` with comments and
// preprocessor lines dropped, whitespace collapsed and private members left out.

#include <filesystem>
#include <string>
#include <string_view>

namespace loa::view::api {

[[nodiscard]] std::string render(const std::filesystem::path& include_dir);

struct GateResult {
    bool ok = false;
    // `api.txt` must be rewritten as `version = <version>\n<rendered>`.
    bool write = false;
    std::string message;
};

// Checks `rendered` against the saved `api.txt` text for `version`; `update` is `UPDATE_VIEW_API=1`.
[[nodiscard]] GateResult gate(std::string_view saved, std::string_view rendered, std::string_view version, bool update);

} // namespace loa::view::api
