#include <doctest/doctest.h>

#include "loa/settings/models.hpp"

using namespace loa::settings;
using namespace loa::settings::omp;

TEST_CASE("yaml edits touch only the edited lines") {
    struct Case {
        const char* name;
        std::string before;
        std::vector<std::string_view> path;
        std::optional<json::Value> value; // none: remove
        std::string after;
    };
    const Case cases[] = {
        {"replace keeps comments", "# top\na: 1 # one\nb: 2\n", {"a"}, json::Value(5), "# top\na: 5 # one\nb: 2\n"},
        {"insert at root", "a: 1\n", {"b"}, json::Value("x y"), "a: 1\nb: x y\n"},
        {"insert nested", "m:\n  a: 1\nz: 0\n", {"m", "b"}, json::Value(true), "m:\n  a: 1\n  b: true\nz: 0\n"},
        {"create parents", "", {"retry", "fallbackChains", "smol"}, json::Value(json::Array{"a/b", "@x"}),
         "retry:\n  fallbackChains:\n    smol:\n      - a/b\n      - \"@x\"\n"},
        {"quote when needed", "a: 1\n", {"a"}, json::Value("yes"), "a: \"yes\"\n"},
        {"4-space indent", "m:\n    a: 1\n", {"m", "b"}, json::Value(2), "m:\n    a: 1\n    b: 2\n"},
        {"flow parent re-rendered", "m: {a: 1}\n", {"m", "b"}, json::Value(2), "m:\n  a: 1\n  b: 2\n"},
        {"empty list", "a: [x]\n", {"a"}, json::Value(json::Array{}), "a: []\n"},
        {"remove prunes parents", "x: 1\nm:\n  n:\n    k: 1\n", {"m", "n", "k"}, std::nullopt, "x: 1\n"},
        {"remove block value", "a:\n  - 1\n  - 2\nb: 3\n", {"a"}, std::nullopt, "b: 3\n"},
        {"quoted key", "\"a b\": 1\n", {"a b"}, json::Value(2), "\"a b\": 2\n"},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto doc = YamlDoc::parse(c.before, "t");
            REQUIRE_MESSAGE(doc, doc.error().msg);
            Path path(c.path.data(), c.path.size());
            if (c.value) REQUIRE_MESSAGE(doc->set(path, *c.value), "set failed");
            else CHECK(doc->remove(path).value());
            CHECK(doc->text() == c.after);
        }
    }
}

TEST_CASE("yaml documents the editor refuses") {
    struct Case {
        const char* name;
        std::string text;
        loa::Errc code;
    };
    const Case cases[] = {
        {"sequence root", "- a\n", loa::Errc::unsupported},
        {"flow root", "{a: 1}\n", loa::Errc::unsupported},
        {"two documents", "a: 1\n---\nb: 2\n", loa::Errc::unsupported},
        {"broken", "a: [\n", loa::Errc::parse},
        {"duplicate key", "a: 1\na: 2\n", loa::Errc::parse},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto doc = YamlDoc::parse(c.text, "t");
            REQUIRE_FALSE(doc);
            CHECK(doc.error().code == c.code);
        }
    }
    auto doc = YamlDoc::parse("a: 1\n", "t").value();
    CHECK_FALSE(doc.remove({"zz"}).value());
    CHECK_FALSE(doc.set({"a", "b"}, 1)); // `a` is a scalar
    CHECK(doc.get({"a"})->as_i64() == 1);
}
