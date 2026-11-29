#include <fstream>
#include <iterator>

#include "../native.hpp"
#include "internal.hpp"

namespace loa::harness::omp::native {

namespace fs = std::filesystem;
namespace json = runtime::json;

Result<> import(const fs::path& path, core::PatchSink& sink, std::string_view node) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return fail(Errc::io, "can't read " + path.string());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    LOA_CHECK(import_str(text, sink, node));
    return core::DomWriter(sink).set(core::NodeId{1}, X_SESSION_FILE, path.string());
}

Result<> export_file(const core::Dom& dom, const fs::path& out) {
    LOA_BIND(text, export_string(dom));
    std::ofstream file(out, std::ios::binary | std::ios::trunc);
    if (!(file << *text) || !file.flush()) return fail(Errc::io, "writing " + out.string());
    return {};
}

std::vector<contracts::NativeSession> discover(const fs::path& home) {
    std::vector<contracts::NativeSession> out;
    for (auto& path : kit::walk(home / ".omp/agent/sessions", 1, [](std::string_view n) { return n.ends_with(".jsonl"); })) {
        std::optional<std::string> title;
        std::ifstream in(path, std::ios::binary);
        if (std::string line; std::getline(in, line))
            if (auto v = json::parse(line); v && kit::jx::str_at(&*v, "type") == "title")
                if (auto t = kit::jx::str_at(&*v, "title")) title = std::string(*t);
        auto project = kit::parent_name(path);
        if (auto s = kit::native_at(detail::HARNESS, std::move(path), std::move(project), std::move(title))) out.push_back(std::move(*s));
    }
    return out;
}

} // namespace loa::harness::omp::native
