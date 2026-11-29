#include <doctest/doctest.h>

#include <string>

#include "support/fixtures.hpp"
#include "terminal/emulator.hpp"
#include "terminal/terminal.hpp"

using namespace loa::ui;
using namespace loa::ui::term;

namespace {

std::string row(const Emulator& e, int r) {
    std::string out;
    for (int c = 0; c < e.size().cols; ++c) {
        const auto cell = e.cell(c, r);
        for (const char32_t ch : cell.text) out += ch < 0x80 ? char(ch) : '?';
        if (cell.text.empty()) out += ' ';
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

} // namespace

TEST_CASE("text, cursor and attributes") {
    Emulator e({20, 5});
    e.advance("hello\r\n\x1b[1;31mred\x1b[0m");
    CHECK(e.screen_text().starts_with("hello\nred"));
    CHECK(row(e, 0) == "hello");
    CHECK(e.cursor().row == 1);
    CHECK(e.cursor().col == 3);
    const auto c = e.cell(0, 1);
    CHECK((c.flags & BOLD) != 0);
    CHECK(c.fg.kind == CellColor::Kind::Indexed);
    CHECK(c.fg.index == 1);
    e.advance("\x1b[38;2;1;2;3mX");
    CHECK(e.cell(3, 1).fg.kind == CellColor::Kind::Rgb);
    CHECK(e.cell(3, 1).fg.rgb == Rgb{1, 2, 3});
}

TEST_CASE("wide characters take two cells") {
    Emulator e({10, 2});
    e.advance("\xe4\xb8\xad" "a");
    CHECK(e.cell(0, 0).width == 2);
    CHECK(e.cell(2, 0).text == U"a");
}

TEST_CASE("scrollback, resize and modes") {
    Emulator e({10, 3});
    for (int i = 0; i < 10; ++i) e.advance("line" + std::to_string(i) + "\r\n");
    CHECK(e.display_offset() == 0);
    e.scroll(2);
    CHECK(e.display_offset() == 2);
    e.scroll_to_bottom();
    CHECK(e.display_offset() == 0);
    CHECK(e.resize({20, 4}));
    CHECK_FALSE(e.resize({20, 4}));
    CHECK(e.size() == Grid{20, 4});
    e.advance("\x1b[?1h\x1b[?2004h\x1b[?1049h");
    CHECK((e.mode() & APP_CURSOR) != 0);
    CHECK((e.mode() & BRACKETED_PASTE) != 0);
    CHECK((e.mode() & ALT_SCREEN) != 0);
    e.advance("\x1b[?1049l");
    CHECK((e.mode() & ALT_SCREEN) == 0);
}

TEST_CASE("events: title, device reports, clipboard, colour overrides") {
    Emulator e({10, 3});
    e.advance("\x1b]2;my title\x07\x1b[6n\x1b]52;c;aGk=\x07\x1b]11;rgb:ff/00/00\x07");
    const auto ev = e.take_events();
    CHECK(ev.title == "my title");
    CHECK(ev.reply.find("\x1b[1;1R") != std::string::npos);
    CHECK(ev.clipboard == "hi");
    CHECK(e.colors()[COLOR_BACKGROUND] == Rgb{255, 0, 0});
    CHECK(e.take_events().reply.empty());
}

TEST_CASE("selection") {
    Emulator e({20, 3});
    e.advance("alpha beta gamma");
    e.select_start(SelectionKind::Semantic, 7, 0, Side::Left);
    CHECK(e.selection_text() == "beta");
    CHECK(e.is_selected(8, 0));
    CHECK_FALSE(e.is_selected(0, 0));
    e.select_start(SelectionKind::Simple, 0, 0, Side::Left);
    e.select_update(4, 0, Side::Right);
    CHECK(e.selection_text() == "alpha");
    e.select_start(SelectionKind::Lines, 3, 0, Side::Left);
    CHECK(e.selection_text() == "alpha beta gamma");
}

TEST_CASE("key encoding") {
    struct Case {
        Key key;
        std::uint8_t mods;
        const char* ch;
        std::uint8_t mode;
        std::string bytes;
    };
    const Case cases[] = {
        {Key::Enter, 0, "", 0, "\r"},
        {Key::Up, 0, "", 0, "\x1b[A"},
        {Key::Up, 0, "", APP_CURSOR, "\x1bOA"},
        {Key::Up, CTRL, "", 0, "\x1b[1;5A"},
        {Key::Char, CTRL, "c", 0, "\x03"},
        {Key::Char, ALT, "x", 0, "\x1bx"},
        {Key::Backspace, 0, "", 0, "\x7f"},
        {Key::F1, 0, "", 0, "\x1bOP"},
        {Key::Delete, 0, "", 0, "\x1b[3~"},
    };
    for (const auto& c : cases) {
        CAPTURE(int(c.key));
        CAPTURE(int(c.mods));
        const auto a = key_action(c.key, c.mods, c.ch, "", c.mode);
        REQUIRE(a);
        CHECK(a->kind == KeyAction::Kind::Send);
        CHECK(a->bytes == c.bytes);
    }
#if defined(__APPLE__)
    const std::uint8_t copy_mods = LOGO;
#else
    const std::uint8_t copy_mods = CTRL | SHIFT;
#endif
    CHECK(key_action(Key::Char, copy_mods, "c", "", 0)->kind == KeyAction::Kind::Copy);
    CHECK(key_action(Key::Char, copy_mods, "v", "", 0)->kind == KeyAction::Kind::Paste);
    CHECK(key_action(Key::PageUp, SHIFT, "", "", 0)->kind == KeyAction::Kind::Scroll);
}

TEST_CASE("paste encoding") {
    CHECK(encode_paste("a\nb", 0) == "a\rb");
    CHECK(encode_paste("a\x1b[201~b", BRACKETED_PASTE) == "\x1b[200~a[201~b\x1b[201~");
}

TEST_CASE("Terminal widget feeds output offscreen") {
    test::app();
    Terminal t("test", [](Grid) -> loa::Result<std::unique_ptr<Pty>> { return loa::fail(loa::Errc::io, "no pty in tests"); });
    t.resize(400, 200);
    t.show();
    t.feed("\x1b]2;titled\x07hi");
    test::pump(20);
    CHECK(t.emulator().screen_text().starts_with("hi"));
    CHECK(t.title() == "titled");
}
