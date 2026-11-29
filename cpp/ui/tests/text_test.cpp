#include <doctest/doctest.h>

#include <chrono>

#include <QFont>
#include <QFontMetrics>

#include "kit/text.hpp"
#include "support/fixtures.hpp"

using namespace loa::ui;

TEST_CASE("fuzzy_match classes and indices") {
    struct Case {
        const char* query;
        const char* title;
        std::optional<MatchClass> cls;
        std::vector<int> indices;
    };
    const Case cases[] = {
        {"set", "Settings", MatchClass::Prefix, {0, 1, 2}},
        {"tab", "Open tab", MatchClass::WordPrefix, {5, 6, 7}},
        {"OS", "open settings", MatchClass::Prefix, {0, 5}},
        {"stg", "Settings", MatchClass::Prefix, {0, 2, 6}},
        {"zzz", "Settings", std::nullopt, {}},
        {"s e t", "Settings", MatchClass::Prefix, {0, 1, 2}},
    };
    for (const auto& c : cases) {
        CAPTURE(c.query);
        CAPTURE(c.title);
        const auto m = fuzzy_match(QString::fromUtf8(c.query), QString::fromUtf8(c.title));
        REQUIRE(m.has_value() == c.cls.has_value());
        if (!m) continue;
        CHECK(m->indices == c.indices);
        if (c.cls != MatchClass::Prefix) CHECK(m->cls == *c.cls);
    }
}

TEST_CASE("fuzzy_filter ranks best first and limits") {
    const QStringList titles{"Close tab", "Settings", "Open settings", "Session tree", "Usage"};
    CHECK(fuzzy_filter("", titles, 10) == std::vector<int>{0, 1, 2, 3, 4});
    CHECK(fuzzy_filter("", titles, 2) == std::vector<int>{0, 1});
    const auto hits = fuzzy_filter("set", titles, 10);
    REQUIRE(hits.size() >= 2);
    CHECK(hits[0] == 1);
    CHECK(hits[1] == 2);
    CHECK(fuzzy_filter("qqq", titles, 10).empty());
}

TEST_CASE("highlight bolds matched characters and escapes HTML") {
    CHECK(highlight("abc", {0, 2}).contains("<b>a</b>"));
    CHECK(highlight("<x>", {}).contains("&lt;x&gt;"));
}

TEST_CASE("format helpers") {
    struct D {
        std::int64_t ms;
        const char* text;
    };
    for (const auto& d : {D{400, "0.4s"}, D{12'000, "12s"}, D{125'000, "2m 5s"}, D{3'780'000, "1h 3m"}})
        CHECK(format_duration(d.ms) == QString::fromUtf8(d.text));
    struct B {
        std::uint64_t bytes;
        const char* text;
    };
    for (const auto& b : {B{512, "512 B"}, B{1536, "1.5 KB"}, B{3u << 20, "3.0 MB"}, B{2'254'857'830, "2.1 GB"}})
        CHECK(format_bytes(b.bytes) == QString::fromUtf8(b.text));
    using namespace std::chrono;
    const auto now = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    CHECK(format_age(now) == "just now");
    CHECK(format_age(now - 5 * 60'000) == "5m ago");
    CHECK(format_age(now - 3 * 3'600'000) == "3h ago");
    CHECK(format_age(now - 2 * 86'400'000) == "2d ago");
}

TEST_CASE("elide keeps short text and a path's last component") {
    test::app();
    const QFontMetrics m{QFont()};
    CHECK(elide("short", m, 1000) == "short");
    const QString path = "/very/long/directory/name/that/does/not/fit/file.txt";
    const auto out = elide(path, m, m.horizontalAdvance("/very/lo\u2026/file.txt"), true);
    CHECK(out.endsWith("/file.txt"));
    CHECK(out.contains(QChar(0x2026)));
    CHECK(m.horizontalAdvance(elide("a fairly long sentence of text", m, 40)) <= 40);
}
