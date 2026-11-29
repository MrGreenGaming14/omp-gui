// SurfaceHub routing: open requests, the open set, events, and the agent tools.

#include "loa/surfaces/hub.hpp"
#include "support.hpp"

namespace surfaces = loa::surfaces;
namespace json = loa::runtime::json;

namespace {

std::shared_ptr<surfaces::SurfaceHub> make_hub(const std::filesystem::path& dir) {
    surfaces::HubConfig config;
    config.screenshot_dir = dir / "shots";
    config.virtual_display = std::string("not in tests");
    return surfaces::SurfaceHub::make(std::move(config));
}

} // namespace

TEST_CASE("URLs are normalized") {
    struct Case {
        const char* in;
        const char* out;
    };
    for (const auto& c : {Case{"example.com", "https://example.com"}, Case{" localhost:3000 ", "http://localhost:3000"}, Case{"127.0.0.1", "http://127.0.0.1"},
                          Case{"about:blank", "about:blank"}, Case{"file:///x", "file:///x"}, Case{"http://a", "http://a"}}) {
        CHECK(surfaces::normalize_url(c.in) == c.out);
    }
}

TEST_CASE("open requests route by kind") {
    auto dir = loa::runtime::TempDir::create();
    test::write_docx(dir->path() / "a.docx");
    auto hub = make_hub(dir->path());
    struct Case {
        const char* name;
        surfaces::OpenRequest req;
        std::optional<loa::Errc> error;
    };
    const Case cases[] = {
        {"document", surfaces::open_request::File{dir->path() / "a.docx"}, std::nullopt},
        {"missing document", surfaces::open_request::File{dir->path() / "b.docx"}, loa::Errc::io},
        {"browser without chrome", surfaces::open_request::Url{"example.com"}, loa::Errc::unsupported},
        {"vm with a bad address", surfaces::open_request::Vm{"no-port", std::nullopt}, loa::Errc::invalid_argument},
        {"vm nobody listens on", surfaces::open_request::Vm{"127.0.0.1:1", std::nullopt}, loa::Errc::unknown},
        {"unknown uri", surfaces::open_request::Uri{test::uri("mcpserver", "x")}, loa::Errc::not_found},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            test::run([&]() -> asio::awaitable<void> {
                auto opened = co_await hub->open(c.req);
                CHECK(opened.has_value() == !c.error);
                if (!opened && c.error != loa::Errc::unknown) CHECK_MESSAGE(opened.error().code == *c.error, opened.error().msg);
            });
        }
    }
}

TEST_CASE("the open set, events and closing") {
    auto dir = loa::runtime::TempDir::create();
    test::write_xlsx(dir->path() / "s.xlsx");
    auto hub = make_hub(dir->path());
    std::vector<std::size_t> events;
    hub->subscribe([&](const surfaces::HubEvent& e) { events.push_back(e.index()); });
    test::run([&]() -> asio::awaitable<void> {
        auto opened = co_await hub->open(surfaces::open_request::File{dir->path() / "s.xlsx"});
        REQUIRE(opened);
        auto again = co_await hub->open(surfaces::open_request::Uri{opened->info.uri});
        REQUIRE(again);
        CHECK(again->surface == opened->surface);
        auto listed = co_await hub->list();
        REQUIRE(listed.size() == 1);
        CHECK(listed[0].open);
        CHECK(listed[0].origin.server() == "docs");
        CHECK(hub->document(opened->info.uri));
        CHECK(co_await hub->close(opened->info.uri));
        CHECK(!hub->opened(opened->info.uri));
        CHECK((co_await hub->close(opened->info.uri)).error().code == loa::Errc::not_found);
    });
    CHECK(events == std::vector<std::size_t>{0, 1});
    auto draft = surfaces::dom_opened(loa::core::NodeId{}, {test::uri("docs", "1"), "s.xlsx", 0, 0, cs::SurfaceMode::Document, {}}, {surfaces::Origin::Kind::Document});
    (void)draft;
}

TEST_CASE("agent tools") {
    auto dir = loa::runtime::TempDir::create();
    test::write_pptx(dir->path() / "p.pptx");
    auto hub = make_hub(dir->path());
    struct Case {
        const char* name;
        std::optional<std::string_view> scope;
        std::string_view tool;
        std::string args;
        bool ok;
        const char* contains;
    };
    std::string uri;
    test::run([&]() -> asio::awaitable<void> {
        auto opened = co_await hub->open(surfaces::open_request::File{dir->path() / "p.pptx"});
        REQUIRE(opened);
        uri = opened->info.uri.as_str();
    });
    const Case cases[] = {
        {"list", std::nullopt, surfaces::LIST, "{}", true, R"("server": "docs")"},
        {"document data", std::nullopt, surfaces::DOCUMENT_DATA, R"({"uri":")" + uri + R"(","query":{"kind":"slides"}})", true, "Hello"},
        {"bad query", std::nullopt, surfaces::DOCUMENT_DATA, R"({"uri":")" + uri + R"(","query":{"kind":"x"}})", false, "unknown query kind"},
        {"documents take no clicks", std::nullopt, surfaces::CLICK, R"({"uri":")" + uri + R"(","x":1,"y":1})", false, "is a document"},
        {"scope filters", "browser", surfaces::LIST, "{}", true, "[]"},
        {"scope rejects other servers", "browser", surfaces::SCREENSHOT, R"({"uri":")" + uri + R"("})", false, "isn't a browser surface"},
        {"docs scope has no clicks", "docs", surfaces::CLICK, "{}", false, "surface_click"},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            test::run([&]() -> asio::awaitable<void> {
                const auto set = surfaces::tool_set(hub, c.scope);
                const loa::contracts::CallCtx ctx;
                auto r = co_await set.call(ctx, std::string(c.tool), *json::parse(c.args));
                CHECK(r.has_value() == c.ok);
                const std::string text = r ? r->joined_text() : r.error();
                CHECK_MESSAGE(text.find(c.contains) != std::string::npos, text);
            });
        }
    }
}
