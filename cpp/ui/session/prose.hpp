#pragma once

// Assistant Markdown (CommonMark plus tables, strikethrough, task lists and autolinks, via md4c) as
// the rich text Qt labels show. Every newline is kept as a line break, as the model wrote it. Each
// fenced code block is followed by a `copy:N` link the transcript answers with the block's code.

#include <string>
#include <string_view>
#include <vector>

#include <QString>

namespace loa::ui {

struct Prose {
    QString html;
    // The code of each fenced block, in document order.
    std::vector<std::string> code;
};

[[nodiscard]] Prose render_markdown(std::string_view source);

} // namespace loa::ui
