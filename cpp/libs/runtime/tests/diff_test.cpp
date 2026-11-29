#include <doctest/doctest.h>

#include <algorithm>
#include <random>
#include <string>

#include "loa/runtime/diff.hpp"

using namespace loa::runtime::diff;

namespace {
// Renders ops as `=a -b +c` over the token texts.
std::string render(const TextDiff& d) {
    std::string out;
    for (const auto& op : d.ops) {
        const char* marks[] = {"=", "-", "+", "~"};
        out += marks[static_cast<int>(op.tag)];
        for (std::size_t i = 0; i < op.old_len && op.tag != Tag::insert; ++i) out += d.old_tokens[op.old_index + i];
        if (op.tag == Tag::replace) out += ">";
        for (std::size_t i = 0; i < op.new_len && op.tag != Tag::equal && op.tag != Tag::delete_; ++i)
            out += d.new_tokens[op.new_index + i];
        out += "|";
    }
    return out;
}
} // namespace

TEST_CASE("diff_lines") {
    struct Case {
        const char* name;
        const char* old;
        const char* new_;
        const char* expected;
    };
    const Case cases[] = {
        {"equal", "a\nb\n", "a\nb\n", "=a\nb\n|"},
        {"both empty", "", "", ""},
        {"insert", "a\nc\n", "a\nb\nc\n", "=a\n|+b\n|=c\n|"},
        {"delete", "a\nb\nc\n", "a\nc\n", "=a\n|-b\n|=c\n|"},
        {"replace", "a\nb\nc\n", "a\nx\nc\n", "=a\n|~b\n>x\n|=c\n|"},
        {"all new", "", "x\ny\n", "+x\ny\n|"},
        {"crlf tokens", "a\r\nb", "a\r\nc", "=a\r\n|~b>c|"},
        {"interleaved", "a\nb\nc\nd\ne\n", "b\nc\nx\ne\nf\n", "-a\n|=b\nc\n|~d\n>x\n|=e\n|+f\n|"},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) { CHECK(render(diff_lines(c.old, c.new_)) == c.expected); }
    }
}

TEST_CASE("diff_words and ratio") {
    const auto d = diff_words("the quick fox", "the slow fox");
    CHECK(render(d) == "=the |~quick>slow|= fox|");
    CHECK(d.ratio() == doctest::Approx(0.8));
    CHECK(diff_lines("", "").ratio() == 1.0f);
}

TEST_CASE("diff_slices rebuilds new with a longest common subsequence") {
    std::mt19937 rng(7);
    for (int round = 0; round < 300; ++round) {
        std::vector<std::uint32_t> a(rng() % 30), b(rng() % 30);
        for (auto& x : a) x = rng() % 4;
        for (auto& x : b) x = rng() % 4;
        std::vector<std::vector<std::size_t>> lcs(a.size() + 1, std::vector<std::size_t>(b.size() + 1));
        for (std::size_t i = a.size(); i-- > 0;)
            for (std::size_t j = b.size(); j-- > 0;)
                lcs[i][j] = a[i] == b[j] ? lcs[i + 1][j + 1] + 1 : std::max(lcs[i + 1][j], lcs[i][j + 1]);
        std::vector<std::uint32_t> rebuilt_a, rebuilt_b;
        std::size_t equal = 0;
        for (const auto& op : diff_slices(a, b)) {
            if (op.tag == Tag::equal) equal += op.old_len;
            CHECK(op.old_index == rebuilt_a.size());
            CHECK(op.new_index == rebuilt_b.size());
            for (std::size_t i = 0; i < op.old_len; ++i) rebuilt_a.push_back(a[op.old_index + i]);
            for (std::size_t i = 0; i < op.new_len; ++i) rebuilt_b.push_back(b[op.new_index + i]);
            if (op.tag == Tag::equal) CHECK(std::equal(a.begin() + op.old_index, a.begin() + op.old_end(), b.begin() + op.new_index));
        }
        CHECK(rebuilt_a == a);
        CHECK(rebuilt_b == b);
        CHECK(equal == lcs[0][0]);
    }
}
