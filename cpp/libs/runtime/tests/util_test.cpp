#include <doctest/doctest.h>

#include "loa/runtime/json.hpp"
#include "loa/runtime/util.hpp"

using namespace loa::runtime;

TEST_CASE("json round trip") {
    const char* cases[] = {
        "null", "true", "-12", "1.5", R"("a\"b\u00e9")", "[]", "{}", R"({"b":[1,{"c":null}],"a":"x"})",
    };
    for (const char* text : cases) {
        SUBCASE(text) {
            auto v = json::parse(text);
            REQUIRE(v);
            auto again = json::parse(json::dump(*v));
            REQUIRE(again);
            CHECK(json::dump(*again) == json::dump(*v));
            CHECK(json::parse(json::dump_pretty(*v)).has_value());
        }
    }
    CHECK_FALSE(json::parse("{"));
    CHECK(json::parse(R"({"k":2})")->find("k")->as_i64() == 2);
}

TEST_CASE("semver") {
    struct Case {
        const char* a;
        const char* b;
        int order; // sign of a <=> b
    };
    const Case cases[] = {
        {"1.2.3", "1.2.3", 0},         {"1.2.3", "1.10.0", -1},           {"1.0.0-alpha", "1.0.0", -1},
        {"1.0.0-alpha.2", "1.0.0-alpha.10", -1}, {"1.0.0-1", "1.0.0-a", -1}, {"1.0.0+b", "1.0.0+a", 1},
    };
    for (const auto& c : cases) {
        SUBCASE((std::string(c.a) + " vs " + c.b).c_str()) {
            const auto a = semver::Version::parse(c.a), b = semver::Version::parse(c.b);
            REQUIRE(a);
            REQUIRE(b);
            const auto cmp = *a <=> *b;
            CHECK((cmp < 0 ? -1 : cmp > 0 ? 1 : 0) == c.order);
            CHECK(a->to_string() == c.a);
        }
    }
    for (const char* bad : {"1.2", "01.2.3", "1.2.3-", "1.2.3-01", "x.y.z"}) {
        SUBCASE(bad) { CHECK(semver::Version::parse(bad).error().code == loa::Errc::parse); }
    }
}

TEST_CASE("text") {
    CHECK(text::valid_utf8("h\xC3\xA9"));
    CHECK_FALSE(text::valid_utf8("\xC0\x80"));
    CHECK_FALSE(text::valid_utf8("\xED\xA0\x80"));
    CHECK(text::lossy("a\xFF" "b") == "a\xEF\xBF\xBD" "b");
    CHECK(text::clip("h\xC3\xA9", 2) == "h");
    CHECK(text::clip_marked("abcdef", 2) == "ab… [4 more bytes]");
    CHECK(text::first_line("\n  hello world \nx", 5) == "hello…");
    CHECK(text::percent_encode("a b/~") == "a%20b%2F~");
    CHECK(text::random_hex(4).size() == 8);
    CHECK(text::uuid_v4().size() == 36);
    CHECK(text::mime_of("x.PNG") == "image/png");
    CHECK(text::trim("\u00a0 x \n") == "x");
    CHECK(text::lines("a\r\nb\n") == std::vector<std::string_view>{"a", "b"});
    const text::Paginator pages{4, 8};
    const auto p = pages.bytes("abcde\nfghijk", 0, 9);
    CHECK(p.range == text::ByteRange{0, 6});
    CHECK(p.next == 6);
    CHECK(pages.size(0) == 4);
    CHECK(shell_quote("it's") == R"('it'\''s')");
    CHECK(parse_version("tool v1.2.3-rc1 (x)") == "1.2.3-rc1");
    CHECK(parse_version("no version") == std::nullopt);
}

TEST_CASE("time") {
    struct Case {
        const char* iso;
        std::optional<std::int64_t> ms;
    };
    const Case cases[] = {
        {"1970-01-01T00:00:00Z", 0},
        {"2024-02-29T12:00:00.5+01:00", 1709204400500},
        {"2016-12-31T23:59:60Z", 1483228799999},
        {"2024-02-30T00:00:00Z", std::nullopt},
        {"2024-01-01", std::nullopt},
    };
    for (const auto& c : cases) {
        SUBCASE(c.iso) { CHECK(time::parse_iso_ms(c.iso) == c.ms); }
    }
    CHECK(time::format_iso_ms(1709204400500) == "2024-02-29T11:00:00.500Z");
    CHECK(time::ago(3'600'000, 0) == "1h ago");
    CHECK(time::until(90'000'000) == "1d 1h");
}
