#include <algorithm>
#include <fstream>

#include "../kit.hpp"
#include "account.hpp"

namespace loa::harness {

// The rows, one per harness directory.
namespace omp { Harness omp_row(); }
namespace omp2 { Harness omp2_row(); }
namespace claude { Harness claude_row(); }
namespace codex { Harness codex_row(); }
namespace opencode { Harness opencode_row(); }
namespace acp { Harness acp_row(); }

std::span<const Harness> catalog() {
    static const std::vector<Harness> rows{omp::omp_row(), claude::claude_row(), codex::codex_row(),
                                           opencode::opencode_row(), acp::acp_row(), omp2::omp2_row()};
    return rows;
}

const Harness* find(std::string_view id) {
    auto rows = catalog();
    auto it = std::ranges::find(rows, id, [](const Harness& h) { return h.meta.id; });
    return it == rows.end() ? nullptr : &*it;
}

std::vector<contracts::HarnessAccount> accounts() {
    std::vector<contracts::HarnessAccount> out;
    for (const auto& h : catalog())
        if (h.account) out.push_back({h.meta, h.account(std::nullopt)});
    return out;
}

Result<> open_url(std::string_view url) { return account::open_url(url); }

std::vector<contracts::NativeSession> discover_native(const std::filesystem::path& home) {
    std::vector<contracts::NativeSession> out;
    for (const auto& h : catalog())
        if (h.native && h.native->list) std::ranges::move(h.native->list(home), std::back_inserter(out));
    std::ranges::stable_sort(out, [](const auto& a, const auto& b) {
        return a.modified != b.modified ? a.modified > b.modified : a.path < b.path;
    });
    return out;
}

std::optional<std::string_view> native_harness_of(const std::filesystem::path& path) {
    const std::string text = path.generic_string();
    if (text.find("/.omp/") != std::string::npos) return "omp";
    if (text.find("/.claude/") != std::string::npos) return "claude-code";
    if (path.filename().string().starts_with("rollout-")) return "codex";
    std::ifstream in(path, std::ios::binary);
    std::string head(4096, '\0');
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    head = kit::utf8_lossy(std::string_view(head.data(), static_cast<std::size_t>(in.gcount())));
    if (path.extension() == ".json" && kit::trim(head).starts_with('{') && head.find("\"info\"") != std::string::npos)
        return "opencode";
    std::string_view first(head);
    first = kit::trim(first.substr(0, first.find('\n')));
    auto value = runtime::json::parse(first);
    if (!value) return std::nullopt;
    const auto type = kit::jx::str_at(&*value, "type");
    if (type == "title" || type == "session") return "omp";
    if (type == "session_meta") return "codex";
    if (value->find("sessionId")) return "claude-code";
    return std::nullopt;
}

} // namespace loa::harness
