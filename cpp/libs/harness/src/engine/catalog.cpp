#include <algorithm>

#include "../kit.hpp"

namespace loa::harness {

std::span<const Harness> catalog() {
    static const std::vector<Harness> rows{kit::omp_row(),      kit::claude_row(), kit::codex_row(),
                                           kit::opencode_row(), kit::acp_row(),    kit::omp2_row()};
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

} // namespace loa::harness
