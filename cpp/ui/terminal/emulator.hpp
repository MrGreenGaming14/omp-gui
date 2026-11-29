#pragma once

// Terminal emulation over libvterm: screen, scrollback, viewport, selection, the modes and colour
// overrides libvterm does not track, and xterm key and paste encoding. Qt-free; libvterm stays in the .cpp.

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace loa::ui::term {

struct Grid {
    int cols = 80, rows = 24;
    friend bool operator==(const Grid&, const Grid&) = default;
};
struct Rgb {
    std::uint8_t r = 0, g = 0, b = 0;
    friend bool operator==(const Rgb&, const Rgb&) = default;
};
// A cell colour as the program set it: the default foreground/background, a palette index or true colour.
struct CellColor {
    enum class Kind : std::uint8_t { Foreground, Background, Indexed, Rgb } kind = Kind::Foreground;
    std::uint8_t index = 0;
    term::Rgb rgb;
};
// Colours the program overrode (OSC 4/10/11/12): 0..256 palette, then foreground, background, cursor.
inline constexpr std::size_t COLOR_FOREGROUND = 256, COLOR_BACKGROUND = 257, COLOR_CURSOR = 258;
using Colors = std::array<std::optional<Rgb>, 259>;

enum Flag : std::uint8_t { BOLD = 1, ITALIC = 2, UNDERLINE = 4, STRIKEOUT = 8, INVERSE = 16, HIDDEN = 32, DIM = 64 };

struct Cell {
    std::u32string text; // empty for blank cells
    CellColor fg;
    CellColor bg{CellColor::Kind::Background, 0, {}};
    std::uint8_t flags = 0;
    std::uint8_t width = 1; // 2 for wide characters, whose next cell is skipped
};

enum class CursorShape : std::uint8_t { Block, Underline, Beam, Hidden };
struct Cursor {
    long row = 0; // viewport row; outside `0..rows` when scrolled away
    int col = 0;
    CursorShape shape = CursorShape::Block;
};

enum Mode : std::uint8_t { APP_CURSOR = 1, BRACKETED_PASTE = 2, ALT_SCREEN = 4, ALTERNATE_SCROLL = 8, MOUSE = 16 };
enum class Side : std::uint8_t { Left, Right };
enum class SelectionKind : std::uint8_t { Simple, Semantic, Lines };

// What output asked of the pane.
struct Events {
    std::string reply;                 // bytes for the program (device reports)
    std::optional<std::string> title;  // empty: reset to the default title
    std::optional<std::string> clipboard, primary;
};

class Emulator {
  public:
    explicit Emulator(Grid size);
    ~Emulator();
    Emulator(const Emulator&) = delete;
    Emulator& operator=(const Emulator&) = delete;

    void advance(std::string_view bytes);
    [[nodiscard]] Events take_events();
    [[nodiscard]] Grid size() const;
    // False when nothing changed.
    bool resize(Grid size);
    [[nodiscard]] std::uint8_t mode() const;

    // Lines scrolled back into history; `lines` is positive up. `page` pages, `edge` top (+) / bottom (-).
    void scroll(int lines);
    void scroll_to_bottom() { scroll(-1 << 30); }
    [[nodiscard]] int display_offset() const;

    void select_start(SelectionKind kind, int col, int row, Side side);
    void select_update(int col, int row, Side side);
    [[nodiscard]] std::optional<std::string> selection_text() const;
    [[nodiscard]] bool is_selected(int col, int row) const;
    // The visible rows, trailing blanks trimmed, joined by newlines.
    [[nodiscard]] std::string screen_text() const;

    [[nodiscard]] Cell cell(int col, int row) const;
    [[nodiscard]] Cursor cursor() const;
    [[nodiscard]] const Colors& colors() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Keys the terminal encodes besides characters.
enum class Key : std::uint8_t {
    Enter, Backspace, Tab, Escape, Space, Up, Down, Right, Left, Home, End, F1, F2, F3, F4, F5, F6, F7, F8, F9, F10,
    F11, F12, Insert, Delete, PageUp, PageDown, Char
};
enum Mod : std::uint8_t { SHIFT = 1, CTRL = 2, ALT = 4, LOGO = 8 };

// What a key press does: bytes for the program, or a pane action.
struct KeyAction {
    enum class Kind : std::uint8_t { Send, Copy, Paste, Scroll } kind = Kind::Send;
    std::string bytes;
    int scroll = 0; // lines up; ±(1<<30) for top/bottom, ±(1<<20) for a page
};
// Pane shortcuts first (Ctrl+Shift+C/V, Cmd+C/V on macOS, Shift+Insert/PageUp/PageDown/Home/End), else the
// xterm bytes; `ch` is the character for `Key::Char`, `typed` the text the key typed.
[[nodiscard]] std::optional<KeyAction> key_action(Key key, std::uint8_t mods, std::string_view ch, std::string_view typed,
                                                  std::uint8_t mode);
// Pasted text: bracketed (escapes removed) when the mode is on, else with line feeds as CRs.
[[nodiscard]] std::string encode_paste(std::string_view text, std::uint8_t mode);

} // namespace loa::ui::term
