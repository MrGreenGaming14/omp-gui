#include "kit/text.hpp"

#include <algorithm>
#include <chrono>
#include <tuple>

#include <QRegularExpression>

namespace loa::ui {
namespace {

bool boundary(const QString& s, int i) {
    if (i == 0) return true;
    const QChar prev = s[i - 1], c = s[i];
    return !prev.isLetterOrNumber() || (prev.isLower() && c.isUpper());
}

// Greedy alignment: earliest match of each query char, optionally only at word starts after a gap.
std::optional<std::vector<int>> align(const QString& q, const QString& lower, const QString& title, bool words) {
    std::vector<int> out;
    int j = 0;
    for (int i = 0; i < q.size(); ++i) {
        for (; j < lower.size(); ++j) {
            const bool run = !out.empty() && out.back() == j - 1;
            if (lower[j] == q[i] && (!words || run || boundary(title, j))) break;
        }
        if (j >= lower.size()) return std::nullopt;
        out.push_back(j++);
    }
    return out;
}

int score(const QString& title, const std::vector<int>& idx) {
    int total = 0;
    for (std::size_t i = 0; i < idx.size(); ++i) {
        total += 16 + (boundary(title, idx[i]) ? 8 : 0);
        if (i == 0) total -= std::min(idx[i], 15);
        else if (idx[i] == idx[i - 1] + 1) total += 12;
        else total -= idx[i] - idx[i - 1] - 1;
    }
    return total;
}

} // namespace

std::optional<Match> fuzzy_match(const QString& query, const QString& title) {
    QString q;
    for (const QChar c : query)
        if (!c.isSpace()) q += c.toLower();
    if (q.isEmpty()) return Match{};
    const QString lower = title.toLower();
    for (int at = lower.indexOf(q); at >= 0; at = lower.indexOf(q, at + 1)) {
        if (!boundary(title, at)) continue;
        std::vector<int> idx(std::size_t(q.size()));
        for (int k = 0; k < q.size(); ++k) idx[std::size_t(k)] = at + k;
        return Match{at == 0 ? MatchClass::Prefix : MatchClass::WordPrefix, score(title, idx), std::move(idx)};
    }
    for (const auto [cls, words] : {std::pair{MatchClass::WordBoundary, true}, std::pair{MatchClass::Fuzzy, false}})
        if (auto idx = align(q, lower, title, words)) return Match{cls, score(title, *idx), std::move(*idx)};
    return std::nullopt;
}

std::vector<int> fuzzy_filter(const QString& query, const QStringList& candidates, int limit) {
    std::vector<std::tuple<MatchClass, int, int, int>> hits;
    const bool empty = query.trimmed().isEmpty();
    for (int i = 0; i < candidates.size(); ++i)
        if (auto m = fuzzy_match(query, candidates[i]))
            hits.emplace_back(m->cls, -m->score, empty ? 0 : int(candidates[i].size()), i);
    std::ranges::sort(hits);
    std::vector<int> out;
    for (int k = 0; k < int(hits.size()) && k < limit; ++k) out.push_back(std::get<3>(hits[std::size_t(k)]));
    return out;
}

QString highlight(const QString& title, const std::vector<int>& indices) {
    QString out;
    std::size_t next = 0;
    for (int i = 0; i < title.size(); ++i) {
        const bool hit = next < indices.size() && indices[next] == i;
        if (hit) ++next;
        const QString c = QString(title[i]).toHtmlEscaped();
        out += hit ? QStringLiteral("<b>%1</b>").arg(c) : c;
    }
    return out;
}

QString format_duration(std::int64_t ms) {
    if (ms < 1'000) return QString::number(double(ms) / 1000.0, 'f', 1) + QLatin1Char('s');
    if (ms < 60'000) return QStringLiteral("%1s").arg(ms / 1000);
    if (ms < 3'600'000) return QStringLiteral("%1m %2s").arg(ms / 60'000).arg(ms % 60'000 / 1000);
    return QStringLiteral("%1h %2m").arg(ms / 3'600'000).arg(ms % 3'600'000 / 60'000);
}

QString format_bytes(std::uint64_t bytes) {
    if (bytes < 1024) return QStringLiteral("%1 B").arg(bytes);
    double v = double(bytes) / 1024.0;
    for (const char* unit : {"KB", "MB"}) {
        if (v < 1024.0) return QStringLiteral("%1 %2").arg(v, 0, 'f', 1).arg(QLatin1String(unit));
        v /= 1024.0;
    }
    return QStringLiteral("%1 GB").arg(v, 0, 'f', 1);
}

QString format_age(std::int64_t unix_ms) {
    using namespace std::chrono;
    const auto now = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    const auto s = std::max<std::int64_t>(0, (now - unix_ms) / 1000);
    if (s < 60) return QStringLiteral("just now");
    if (s < 3600) return QStringLiteral("%1m ago").arg(s / 60);
    if (s < 86400) return QStringLiteral("%1h ago").arg(s / 3600);
    return QStringLiteral("%1d ago").arg(s / 86400);
}

QString elide(const QString& text, const QFontMetrics& metrics, int width, bool path) {
    if (metrics.horizontalAdvance(text) <= width) return text;
    const int sep = path ? int(text.lastIndexOf(QRegularExpression(QStringLiteral("[/\\\\]")))) : -1;
    if (sep <= 0) return metrics.elidedText(text, Qt::ElideRight, width);
    const QString tail = QStringLiteral("\u2026") + text.mid(sep);
    if (metrics.horizontalAdvance(tail) > width) return metrics.elidedText(text.mid(sep + 1), Qt::ElideRight, width);
    QString head = text.left(sep);
    while (!head.isEmpty() && metrics.horizontalAdvance(head + tail) > width) head.chop(1);
    return head + tail;
}

} // namespace loa::ui
