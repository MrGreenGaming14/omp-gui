#include <doctest/doctest.h>

#include "loa/contracts/session.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/contracts/tools.hpp"

using namespace loa::contracts;

TEST_CASE("derived titles") {
    struct Case {
        const char* input;
        std::optional<std::string> expected;
    };
    const Case cases[] = {
        {"", std::nullopt},
        {"  \n\t\n", std::nullopt},
        {"\n  fix the build  \r\nmore", "fix the build"},
        {"0123456789012345678901234567890123456789012345678901234567890123", "012345678901234567890123456789012345678901234567890123456789…"},
    };
    for (const auto& c : cases) {
        CAPTURE(c.input);
        CHECK(derived_title(c.input) == c.expected);
    }
}

TEST_CASE("surface uris") {
    struct Case {
        const char* text;
        const char* server; // nullptr: rejected
        const char* name;
    };
    const Case cases[] = {{"surface://browser/tab1", "browser", "tab1"},
                          {"surface://vm/a/b", "vm", "a/b"},
                          {"surface:///x", nullptr, nullptr},
                          {"surface://browser/", nullptr, nullptr},
                          {"http://browser/x", nullptr, nullptr}};
    for (const auto& c : cases) {
        CAPTURE(c.text);
        auto uri = surface::SurfaceUri::parse(c.text);
        REQUIRE(uri.has_value() == (c.server != nullptr));
        if (!uri) continue;
        CHECK(uri->server() == c.server);
        CHECK(uri->name() == c.name);
    }
}

TEST_CASE("tool calls and frame lag") {
    const std::vector<ToolSpec> tools{{"echo", "", "{}", true, false, [](const CallCtx& ctx, const Json& a) {
                                           return loa::Result<ToolOutput>(ToolOutput::text(
                                               ctx.session_id + ":" + args::opt_string(a, "x").value_or("-")));
                                       }}};
    struct Case {
        const char* name;
        const char* args;
        const char* out; // nullptr: error
    };
    const Case cases[] = {{"echo", R"({"x":"hi"})", "s:hi"}, {"echo", "  ", "s:-"}, {"echo", "{", nullptr},
                          {"nope", "{}", nullptr}};
    for (const auto& c : cases) {
        auto r = call_tool(tools, {"s"}, c.name, c.args);
        REQUIRE(r.has_value() == (c.out != nullptr));
        if (r) CHECK(r->joined_text() == c.out);
    }
    surface::FrameSender sender(2);
    auto rx = sender.subscribe();
    for (std::uint64_t i = 1; i <= 3; ++i) sender.send(std::make_shared<surface::Frame>(surface::Frame{.seq = i}));
    CHECK(rx->take_lagged() == 1);
    CHECK(rx->try_recv()->seq == 2);
}
