#pragma once

// Text helpers: fuzzy matching for pickers and the palette, highlighting, durations, sizes and
// elision.

#include <cstdint>
#include <optional>
#include <vector>

#include <QFontMetrics>
#include <QString>
#include <QStringList>

namespace loa::ui {

// How a query lines up with a title; lower ranks first.
enum class MatchClass : std::uint8_t { Prefix, WordPrefix, WordBoundary, Fuzzy };

struct Match {
    MatchClass cls = MatchClass::Prefix;
    int score = 0;
    // Matched character indices into the title, ascending.
    std::vector<int> indices;
};

// The query's characters (whitespace ignored, case folded) in the title, in order.
[[nodiscard]] std::optional<Match> fuzzy_match(const QString& query, const QString& title);
// Indices of `candidates` matching `query`, best first (class, score, shorter, earlier), at most
// `limit`. An empty query keeps the order.
[[nodiscard]] std::vector<int> fuzzy_filter(const QString& query, const QStringList& candidates, int limit);
// `title` as HTML with the matched characters bold.
[[nodiscard]] QString highlight(const QString& title, const std::vector<int>& indices);

// "0.4s", "12s", "2m 5s", "1h 3m".
[[nodiscard]] QString format_duration(std::int64_t ms);
// "512 B", "1.5 KB", "3.0 MB", "2.1 GB".
[[nodiscard]] QString format_bytes(std::uint64_t bytes);
// "just now", "5m ago", "3h ago", "2d ago" for a unix time in ms.
[[nodiscard]] QString format_age(std::int64_t unix_ms);
// `text` shortened with `…` to fit `width`; a path keeps its last component.
[[nodiscard]] QString elide(const QString& text, const QFontMetrics& metrics, int width, bool path = false);

} // namespace loa::ui
