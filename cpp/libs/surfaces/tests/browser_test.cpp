// Browser: input mapping and key events, page outlines, Chrome discovery, and a live tab when a
// Chrome is installed.

#include "loa/surfaces/browser.hpp"
#include "support.hpp"

namespace browser = loa::surfaces::browser;
namespace json = loa::runtime::json;

TEST_CASE("surface input becomes CDP commands") {
    struct Case {
        const char* name;
        std::vector<cs::Input> inputs;
        const char* method;
        std::vector<const char*> contains;
    };
    const Case cases[] = {
        {"move", {cs::input::MouseMove{3, 4}}, "Input.dispatchMouseEvent", {R"("type":"mouseMoved")", R"("button":"none")"}},
        {"double click", {cs::input::MouseButton{1, 1, cs::MouseButton::Left, true, {}}, cs::input::MouseButton{1, 1, cs::MouseButton::Left, false, {}},
                          cs::input::MouseButton{1, 1, cs::MouseButton::Left, true, {.shift = true}}},
         "Input.dispatchMouseEvent", {R"("type":"mousePressed")", R"("clickCount":2)", R"("modifiers":8)", R"("buttons":1)"}},
        {"wheel", {cs::input::Scroll{5, 6, 0, 40, {}}}, "Input.dispatchMouseEvent", {R"("type":"mouseWheel")", R"("deltaY":40)"}},
        {"enter", {cs::input::Key{"Enter", "Enter", true, {}}}, "Input.dispatchKeyEvent", {R"("type":"keyDown")", R"("text":"\r")", R"("windowsVirtualKeyCode":13)"}},
        {"letter", {cs::input::Key{"a", "KeyA", true, {}}}, "Input.dispatchKeyEvent", {R"("type":"rawKeyDown")", R"("code":"KeyA")"}},
        {"right shift", {cs::input::Key{"Shift", "ShiftRight", false, {}}}, "Input.dispatchKeyEvent", {R"("type":"keyUp")", R"("location":2)"}},
        {"text", {cs::input::Text{"héllo"}}, "Input.insertText", {R"("text":"héllo")"}},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            browser::InputMapper mapper;
            std::optional<browser::Command> last;
            for (const auto& in : c.inputs) last = mapper.map(in, browser::InputMapper::Clock::now());
            REQUIRE(last);
            CHECK(last->method == c.method);
            const auto params = json::dump(last->params);
            for (const auto* part : c.contains) CHECK_MESSAGE(params.find(part) != std::string::npos, params);
        }
    }
    browser::InputMapper mapper;
    CHECK(!mapper.map(cs::input::Text{""}, {}));
    CHECK(mapper.map(cs::input::Resize{99999, 0}, {})->resize == std::pair<std::uint32_t, std::uint32_t>{browser::MAX_EDGE, 1});
}

TEST_CASE("outline keeps visible interactive elements") {
    const auto ax = json::parse(R"([
        {"role":{"value":"button"},"name":{"value":" Go "},"backendDOMNodeId":10},
        {"role":{"value":"link"},"name":{"value":"Far"},"backendDOMNodeId":11},
        {"role":{"value":"paragraph"},"backendDOMNodeId":12},
        {"role":{"value":"textbox"},"ignored":true,"backendDOMNodeId":10}])");
    const auto snapshot = json::parse(R"({"documents":[{"scrollOffsetY":100,"nodes":{"backendNodeId":[10,11,12]},
        "layout":{"nodeIndex":[0,1,2],"bounds":[[10,120,50,20],[0,5000,10,10],[0,0,100,100]]}}]})");
    const auto nodes = browser::outline_from(*ax, *snapshot, 800, 600);
    REQUIRE(nodes.size() == 2);
    CHECK(nodes[0] == browser::OutlineNode{"button", "Go", {10, 20, 50, 20}, true});
    CHECK(nodes[1].role == "link");
    CHECK(!nodes[1].visible);
}

TEST_CASE("Chrome discovery searches PATH and the Playwright cache") {
    auto home = loa::runtime::TempDir::create();
    const auto make = [](const std::filesystem::path& p) {
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p) << "#!/bin/sh\n";
        std::filesystem::permissions(p, std::filesystem::perms::owner_all);
    };
#if defined(__linux__)
    make(home->path() / "bin/chromium");
    make(home->path() / ".cache/ms-playwright/chromium-100/chrome-linux64/chrome");
    make(home->path() / ".cache/ms-playwright/chromium-200/chrome-linux64/chrome");
    make(home->path() / ".cache/ms-playwright/chromium_headless_shell-300/chrome-headless-shell-linux64/chrome-headless-shell");
    const auto path = (home->path() / "bin").string();
    const auto found = browser::chrome_candidates(path, home->path(), false);
    REQUIRE(found.size() >= 4);
    CHECK(found[0] == home->path() / "bin/chromium");
    const auto pos = [&](std::string_view part) { return std::ranges::find_if(found, [&](auto& p) { return p.string().find(part) != std::string::npos; }); };
    CHECK(pos("chromium-200") < pos("chromium-100"));
    CHECK(pos("chromium-100") < pos("headless_shell"));
    CHECK(std::ranges::none_of(browser::chrome_candidates(path, home->path(), true), [](auto& p) { return p.string().find("headless") != std::string::npos; }));
#else
    MESSAGE("SKIP: POSIX executable bits");
#endif
}

TEST_CASE("a live tab over CDP") {
    auto config = browser::BrowserConfig::discover();
    if (!config) {
        MESSAGE("SKIP: no Chrome installed");
        return;
    }
    config->sandbox = false;
    test::run([&]() -> asio::awaitable<void> {
        auto server = co_await browser::BrowserServer::launch(*config);
        REQUIRE_MESSAGE(server, server.error().msg);
        auto tab = co_await (*server)->open_tab("data:text/html,<title>T</title><button>Press</button>");
        REQUIRE_MESSAGE(tab, tab.error().msg);
        CHECK((*tab)->info().name == "T");
        auto text = co_await (*tab)->page_text();
        CHECK(text.value_or("") == "Press");
        auto outline = co_await (*tab)->outline();
        REQUIRE(outline);
        CHECK(std::ranges::any_of(*outline, [](auto& n) { return n.role == "button" && n.name == "Press"; }));
        auto png = co_await (*tab)->screenshot();
        CHECK((png && loa::surfaces::png_size(*png)));
        CHECK(co_await (*server)->close_tab((*tab)->uri()));
        CHECK(co_await (*server)->shutdown());
    });
}
