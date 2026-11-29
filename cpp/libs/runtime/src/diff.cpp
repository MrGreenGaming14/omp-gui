#include "loa/runtime/diff.hpp"

#include <unordered_map>

#include "loa/runtime/util.hpp"

namespace loa::runtime::diff {

namespace {

using Seq = std::span<const std::uint32_t>;
using isize = std::ptrdiff_t;

struct Snake {
    isize x0, y0, x1, y1;
};

// Appends an op, merging it into the previous one of the same tag.
void add(std::vector<Op>& ops, Tag tag, std::size_t oi, std::size_t ol, std::size_t ni, std::size_t nl) {
    if (ol == 0 && nl == 0) return;
    if (!ops.empty() && ops.back().tag == tag) {
        ops.back().old_len += ol;
        ops.back().new_len += nl;
        return;
    }
    ops.push_back({tag, oi, ol, ni, nl});
}

// Myers' middle snake of two non-empty sequences in linear space.
Snake middle(Seq a, Seq b, std::vector<isize>& vf, std::vector<isize>& vb) {
    const isize n = static_cast<isize>(a.size()), m = static_cast<isize>(b.size()), delta = n - m;
    const isize max = (n + m + 1) / 2 + 1;
    const bool odd = (delta & 1) != 0;
    vf.assign(static_cast<std::size_t>(2 * max + 3), 0);
    vb.assign(vf.size(), 0);
    const auto at = [max](std::vector<isize>& v, isize k) -> isize& { return v[static_cast<std::size_t>(k + max + 1)]; };
    for (isize d = 0; d <= max; ++d) {
        for (isize k = -d; k <= d; k += 2) {
            isize x = (k == -d || (k != d && at(vf, k - 1) < at(vf, k + 1))) ? at(vf, k + 1) : at(vf, k - 1) + 1;
            const isize x0 = x, y0 = x - k;
            for (isize y = y0; x < n && y < m && a[x] == b[y]; ++y) ++x;
            at(vf, k) = x;
            const isize kb = delta - k;
            if (odd && kb >= -(d - 1) && kb <= d - 1 && x + at(vb, kb) >= n) return {x0, y0, x, x - k};
        }
        for (isize k = -d; k <= d; k += 2) {
            isize x = (k == -d || (k != d && at(vb, k - 1) < at(vb, k + 1))) ? at(vb, k + 1) : at(vb, k - 1) + 1;
            const isize x0 = x, y0 = x - k;
            for (isize y = y0; x < n && y < m && a[n - x - 1] == b[m - y - 1]; ++y) ++x;
            at(vb, k) = x;
            const isize kf = delta - k;
            if (!odd && kf >= -d && kf <= d && at(vf, kf) + x >= n) return {n - x, m - (x - k), n - x0, m - y0};
        }
    }
    return {0, 0, 0, 0}; // unreachable for non-empty inputs
}

void conquer(Seq a, Seq b, std::size_t ai, std::size_t bi, std::vector<Op>& ops, std::vector<isize>& vf, std::vector<isize>& vb) {
    std::size_t pre = 0;
    while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) ++pre;
    add(ops, Tag::equal, ai, pre, bi, pre);
    a = a.subspan(pre), b = b.subspan(pre), ai += pre, bi += pre;
    std::size_t suf = 0;
    while (suf < a.size() && suf < b.size() && a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) ++suf;
    a = a.first(a.size() - suf), b = b.first(b.size() - suf);
    if (a.empty() || b.empty()) {
        add(ops, a.empty() ? Tag::insert : Tag::delete_, ai, a.size(), bi, b.size());
    } else {
        const auto s = middle(a, b, vf, vb);
        const auto x0 = static_cast<std::size_t>(s.x0), y0 = static_cast<std::size_t>(s.y0);
        const auto x1 = static_cast<std::size_t>(s.x1), y1 = static_cast<std::size_t>(s.y1);
        conquer(a.first(x0), b.first(y0), ai, bi, ops, vf, vb);
        add(ops, Tag::equal, ai + x0, x1 - x0, bi + y0, y1 - y0);
        conquer(a.subspan(x1), b.subspan(y1), ai + x1, bi + y1, ops, vf, vb);
    }
    add(ops, Tag::equal, ai + a.size(), suf, bi + b.size(), suf);
}

std::vector<std::string_view> tokenize_lines(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t last = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\n' && s[i] != '\r') continue;
        const auto end = (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ? i + 2 : i + 1;
        out.push_back(s.substr(last, end - last));
        last = end;
        i = end - 1;
    }
    if (last < s.size()) out.push_back(s.substr(last));
    return out;
}

std::vector<std::string_view> tokenize_words(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0, pos = 0;
    bool current_ws = false;
    while (pos < s.size()) {
        std::size_t width = 1;
        const bool ws = text::is_whitespace(text::decode(s, pos, width));
        if (ws != current_ws) {
            if (pos > start) out.push_back(s.substr(start, pos - start));
            start = pos;
            current_ws = ws;
        }
        pos += width;
    }
    if (start < s.size()) out.push_back(s.substr(start));
    return out;
}

TextDiff diff_tokens(std::vector<std::string_view> old_tokens, std::vector<std::string_view> new_tokens) {
    std::unordered_map<std::string_view, std::uint32_t> ids;
    std::vector<std::uint32_t> a, b;
    a.reserve(old_tokens.size());
    b.reserve(new_tokens.size());
    for (const auto t : old_tokens) a.push_back(ids.try_emplace(t, static_cast<std::uint32_t>(ids.size())).first->second);
    for (const auto t : new_tokens) b.push_back(ids.try_emplace(t, static_cast<std::uint32_t>(ids.size())).first->second);
    TextDiff out{std::move(old_tokens), std::move(new_tokens), diff_slices(a, b)};
    return out;
}


} // namespace

std::vector<Op> diff_slices(Seq old, Seq new_) {
    std::vector<Op> raw, out;
    std::vector<isize> vf, vb;
    conquer(old, new_, 0, 0, raw, vf, vb);
    // Adjacent deletes and inserts between two equal runs become one replace.
    for (const auto& op : raw) {
        if (op.tag != Tag::equal && !out.empty() && out.back().tag != Tag::equal) {
            auto& last = out.back();
            if (op.tag == Tag::insert) last.new_len += op.new_len;
            else last.old_len += op.old_len, last.new_index = std::min(last.new_index, op.new_index);
            last.tag = last.old_len == 0 ? Tag::insert : last.new_len == 0 ? Tag::delete_ : Tag::replace;
            continue;
        }
        out.push_back(op);
    }
    return out;
}

float TextDiff::ratio() const noexcept {
    std::size_t matches = 0;
    for (const auto& op : ops)
        if (op.tag == Tag::equal) matches += op.old_len;
    const auto len = old_tokens.size() + new_tokens.size();
    return len == 0 ? 1.0f : 2.0f * static_cast<float>(matches) / static_cast<float>(len);
}

TextDiff diff_lines(std::string_view old, std::string_view new_) { return diff_tokens(tokenize_lines(old), tokenize_lines(new_)); }
TextDiff diff_words(std::string_view old, std::string_view new_) { return diff_tokens(tokenize_words(old), tokenize_words(new_)); }

} // namespace loa::runtime::diff
