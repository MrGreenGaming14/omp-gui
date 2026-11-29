// Native session files shared by the harness rows: walking a harness's store and lossless
// residuals for round trips.

#include <chrono>
#include <cstdlib>

#include "../kit.hpp"
#include "loa/runtime/fs.hpp"

namespace loa::harness::kit {

namespace fs = std::filesystem;
namespace json = runtime::json;

std::optional<contracts::NativeSession> native_at(std::string_view harness, fs::path path, std::optional<std::string> project,
                                                  std::optional<std::string> title) {
    std::error_code ec;
    const auto status = fs::status(path, ec);
    if (ec || !fs::exists(status)) return std::nullopt;
    std::uint64_t size = fs::is_regular_file(status) ? fs::file_size(path, ec) : 0;
    if (ec) return std::nullopt;
    std::int64_t modified = 0;
    if (auto time = fs::last_write_time(path, ec); !ec) {
        const auto since = std::chrono::clock_cast<std::chrono::system_clock>(time).time_since_epoch();
        modified = std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(since).count());
    }
    return contracts::NativeSession{std::string(harness), std::move(path), std::move(project), std::move(title), modified, size};
}

std::vector<fs::path> walk(const fs::path& dir, std::size_t depth, const std::function<bool(std::string_view)>& keep) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code type_ec;
        const auto type = it->symlink_status(type_ec).type(); // symlinks are not followed
        if (type_ec) continue;
        if (type == fs::file_type::directory && depth > 0) {
            auto below = walk(it->path(), depth - 1, keep);
            out.insert(out.end(), std::make_move_iterator(below.begin()), std::make_move_iterator(below.end()));
        } else if (type == fs::file_type::regular && depth == 0 && keep(it->path().filename().string())) {
            out.push_back(it->path());
        }
    }
    return out;
}

std::optional<std::string> parent_name(const fs::path& path) {
    auto name = path.parent_path().filename();
    if (name.empty() || name == "." || name == "..") return std::nullopt;
    return name.string();
}

fs::path config_dir(const char* variable, std::string_view fallback) {
    if (const char* value = std::getenv(variable); value && *value) return value;
    if (auto home = runtime::fs::home()) return *home / fallback;
    return fs::path(fallback);
}

namespace residual {

std::string attr_name(std::string_view harness) { return "x-" + std::string(harness); }

Obj take(Obj& obj, std::span<const std::string_view> keep) {
    Obj gone;
    std::erase_if(obj, [&](auto& entry) {
        if (std::ranges::find(keep, std::string_view(entry.first)) != keep.end()) return false;
        gone.push_back(std::move(entry));
        return true;
    });
    return gone;
}

Obj restore(const core::Node& node, std::string_view harness) {
    auto text = node.str_attr(attr_name(harness));
    auto parsed = text ? json::parse(*text) : fail(Errc::not_found, "");
    if (parsed)
        if (auto* obj = parsed->as_object()) return std::move(*obj);
    return {};
}

std::pair<std::string, std::vector<core::Value>> join_parts(std::span<const std::string_view> parts, std::string_view separator) {
    std::pair<std::string, std::vector<core::Value>> out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.first.append(separator);
        out.first.append(parts[i]);
        out.second.emplace_back(static_cast<std::int64_t>(parts[i].size()));
    }
    return out;
}

std::optional<std::vector<std::string_view>> split_parts(std::string_view text, std::string_view separator,
                                                         std::span<const core::Value> lengths) {
    std::vector<std::string_view> pieces;
    std::string_view rest = text;
    for (std::size_t index = 0; index < lengths.size(); ++index) {
        if (index > 0) {
            if (!rest.starts_with(separator)) return std::nullopt;
            rest.remove_prefix(separator.size());
        }
        auto length = lengths[index].as_int();
        if (!length || *length < 0 || static_cast<std::size_t>(*length) > rest.size()) return std::nullopt;
        const auto len = static_cast<std::size_t>(*length);
        if (len < rest.size() && (static_cast<unsigned char>(rest[len]) & 0xC0) == 0x80) return std::nullopt; // mid-UTF-8
        pieces.push_back(rest.substr(0, len));
        rest.remove_prefix(len);
    }
    if (!rest.empty()) return std::nullopt;
    return pieces;
}

} // namespace residual

} // namespace loa::harness::kit
