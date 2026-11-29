#include "terminal/emulator.hpp"

#include <algorithm>
#include <charconv>
#include <deque>
#include <span>
#include <utility>

#include <vterm.h>

namespace loa::ui::term {
namespace {

constexpr std::size_t SCROLLBACK = 10'000;
constexpr std::uint32_t WIDE_SPACER = 0xFFFFFFFFU;
constexpr std::u32string_view SEMANTIC_ESCAPE = U",\u2502`|:\"' ()[]{}<>\t";
constexpr int PAGE = 1 << 20, EDGE = 1 << 30;

void append_utf8(std::string& out, char32_t c) {
    if (c < 0x80) return out.push_back(char(c));
    if (c < 0x800) {
        out.push_back(char(0xC0 | (c >> 6)));
    } else if (c < 0x10000) {
        out.push_back(char(0xE0 | (c >> 12)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (c >> 18)));
        out.push_back(char(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
    }
    out.push_back(char(0x80 | (c & 0x3F)));
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    for (;;) {
        const auto at = s.find(sep);
        out.push_back(s.substr(0, at));
        if (at == std::string_view::npos) return out;
        s.remove_prefix(at + 1);
    }
}

std::optional<unsigned> number(std::string_view s, int base = 10) {
    unsigned v = 0;
    if (s.empty() || std::from_chars(s.data(), s.data() + s.size(), v, base).ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

// `rgb:r/g/b` (1..4 hex digits per channel) or `#rrggbb`.
std::optional<Rgb> parse_color(std::string_view spec) {
    const auto hex = [](std::string_view s) -> std::optional<std::uint8_t> {
        const auto v = s.size() <= 4 ? number(s, 16) : std::nullopt;
        if (!v) return std::nullopt;
        const unsigned max = (1U << (4 * s.size())) - 1;
        return std::uint8_t((*v * 255 + max / 2) / max);
    };
    std::vector<std::string_view> parts;
    if (spec.starts_with("rgb:")) parts = split(spec.substr(4), '/');
    else if (spec.size() == 7 && spec[0] == '#') parts = {spec.substr(1, 2), spec.substr(3, 2), spec.substr(5, 2)};
    if (parts.size() != 3) return std::nullopt;
    auto r = hex(parts[0]), g = hex(parts[1]), b = hex(parts[2]);
    if (!r || !g || !b) return std::nullopt;
    return Rgb{*r, *g, *b};
}

} // namespace

struct Emulator::Impl {
    struct Point {
        long line = 0, col = 0;
        friend auto operator<=>(const Point&, const Point&) = default;
    };
    struct Selection {
        SelectionKind kind;
        Point start, end;
        Side start_side, end_side;
    };

    VTerm* vt = nullptr;
    VTermScreen* screen = nullptr;
    VTermState* state = nullptr;
    Grid size;
    std::deque<std::vector<VTermScreenCell>> scrollback;
    std::size_t offset = 0;
    Events events;
    std::string title, clip, osc;
    VTermSelectionMask clip_mask{};
    char selection_buffer[4096]{};
    // Modes libvterm keeps private, tracked from the byte stream.
    bool app_cursor = false, bracketed = false, alternate_scroll = true, alt_screen = false, cursor_visible = true;
    int mouse = 0, cursor_shape = VTERM_PROP_CURSORSHAPE_BLOCK;
    Colors overrides{};
    std::optional<Selection> selection;
    enum class Scan : std::uint8_t { Ground, Escape, Csi } scan = Scan::Ground;
    std::string csi;

    explicit Impl(Grid s) : size(s) {
        vt = vterm_new(rows(), cols());
        vterm_set_utf8(vt, 1);
        vterm_output_set_callback(vt, &Impl::on_output, this);
        screen = vterm_obtain_screen(vt);
        static const VTermScreenCallbacks callbacks{
            .damage = nullptr, .moverect = nullptr, .movecursor = nullptr, .settermprop = &Impl::on_prop, .bell = nullptr,
            .resize = nullptr, .sb_pushline = &Impl::on_push, .sb_popline = &Impl::on_pop, .sb_clear = &Impl::on_sb_clear};
        vterm_screen_set_callbacks(screen, &callbacks, this);
        static const VTermStateFallbacks fallbacks{
            .control = nullptr, .csi = nullptr, .osc = &Impl::on_osc, .dcs = nullptr, .apc = nullptr, .pm = nullptr, .sos = nullptr};
        vterm_screen_set_unrecognised_fallbacks(screen, &fallbacks, this);
        vterm_screen_enable_altscreen(screen, 1);
        vterm_screen_enable_reflow(screen, true);
        vterm_screen_reset(screen, 1);
        state = vterm_obtain_state(vt);
        static const VTermSelectionCallbacks selection_callbacks{.set = &Impl::on_selection, .query = nullptr};
        vterm_state_set_selection_callbacks(state, &selection_callbacks, this, selection_buffer, sizeof selection_buffer);
    }
    ~Impl() { vterm_free(vt); }

    [[nodiscard]] int rows() const { return std::max(size.rows, 1); }
    [[nodiscard]] int cols() const { return std::max(size.cols, 2); }
    static Impl& self(void* user) { return *static_cast<Impl*>(user); }

    static void on_output(const char* s, std::size_t len, void* user) { self(user).events.reply.append(s, len); }
    static int on_prop(VTermProp prop, VTermValue* val, void* user) {
        auto& i = self(user);
        switch (prop) {
        case VTERM_PROP_ALTSCREEN:
            i.alt_screen = val->boolean != 0;
            i.offset = 0;
            i.selection.reset();
            break;
        case VTERM_PROP_MOUSE: i.mouse = val->number; break;
        case VTERM_PROP_CURSORVISIBLE: i.cursor_visible = val->boolean != 0; break;
        case VTERM_PROP_CURSORSHAPE: i.cursor_shape = val->number; break;
        case VTERM_PROP_TITLE:
            if (val->string.initial) i.title.clear();
            i.title.append(val->string.str, val->string.len);
            if (val->string.final) i.events.title = i.title;
            break;
        default: break;
        }
        return 1;
    }
    static int on_push(int cols, const VTermScreenCell* cells, void* user) {
        auto& i = self(user);
        i.scrollback.emplace_back(cells, cells + cols);
        if (i.scrollback.size() > SCROLLBACK) {
            i.scrollback.pop_front();
            if (i.selection && (--i.selection->start.line < 0 || --i.selection->end.line < 0)) i.selection.reset();
        } else if (i.offset > 0) {
            // The viewport stays on the lines it shows while output arrives.
            i.offset = std::min(i.offset + 1, i.scrollback.size());
        }
        return 1;
    }
    static int on_pop(int cols, VTermScreenCell* cells, void* user) {
        auto& i = self(user);
        if (i.scrollback.empty()) return 0;
        const auto& line = i.scrollback.back();
        for (int c = 0; c < cols; ++c) cells[c] = std::size_t(c) < line.size() ? line[std::size_t(c)] : i.blank();
        i.scrollback.pop_back();
        i.offset = std::min(i.offset, i.scrollback.size());
        return 1;
    }
    static int on_sb_clear(void* user) {
        auto& i = self(user);
        i.scrollback.clear();
        i.offset = 0;
        i.selection.reset();
        return 1;
    }
    static int on_selection(VTermSelectionMask mask, VTermStringFragment frag, void* user) {
        auto& i = self(user);
        if (frag.initial) i.clip.clear(), i.clip_mask = mask;
        i.clip.append(frag.str, frag.len);
        if (frag.final) ((i.clip_mask & VTERM_SELECTION_CLIPBOARD) ? i.events.clipboard : i.events.primary) = i.clip;
        return 1;
    }
    static int on_osc(int command, VTermStringFragment frag, void* user) {
        auto& i = self(user);
        if (!(command == 4 || (command >= 10 && command <= 12) || command == 104 || (command >= 110 && command <= 112))) return 0;
        if (frag.initial) i.osc.clear();
        i.osc.append(frag.str, frag.len);
        if (frag.final) i.apply_osc(command, i.osc);
        return 1;
    }

    // OSC 4/10/11/12 set colours, 104/110/111/112 reset them; queries (`?`) are ignored.
    void apply_osc(int command, std::string_view body) {
        if (command == 4) {
            const auto parts = split(body, ';');
            for (std::size_t k = 0; k + 1 < parts.size(); k += 2)
                if (const auto index = number(parts[k]); index && *index < 256)
                    if (auto rgb = parse_color(parts[k + 1])) overrides[*index] = *rgb;
        } else if (command <= 12) {
            if (auto rgb = parse_color(body)) overrides[COLOR_FOREGROUND + std::size_t(command - 10)] = *rgb;
        } else if (command == 104) {
            if (body.empty()) std::fill(overrides.begin(), overrides.begin() + 256, std::nullopt);
            for (const auto part : split(body, ';'))
                if (const auto index = number(part); index && *index < 256) overrides[*index].reset();
        } else {
            overrides[COLOR_FOREGROUND + std::size_t(command - 110)].reset();
        }
    }

    // DECSET/DECRST of the modes the pane needs (1, 2004, 1007), and RIS.
    void scan_modes(std::string_view bytes) {
        for (const char ch : bytes) {
            const auto b = std::uint8_t(ch);
            if (scan == Scan::Ground) {
                if (b == 0x1b) scan = Scan::Escape;
            } else if (scan == Scan::Escape) {
                if (b == '[') {
                    scan = Scan::Csi;
                    csi.clear();
                    continue;
                }
                if (b == 'c') app_cursor = bracketed = false, alternate_scroll = true;
                scan = b == 0x1b ? Scan::Escape : Scan::Ground;
            } else if (b >= 0x40 && b <= 0x7e) {
                if ((b == 'h' || b == 'l') && csi.starts_with('?'))
                    for (const auto p : split(std::string_view(csi).substr(1), ';')) {
                        const auto n = number(p);
                        if (n == 1u) app_cursor = b == 'h';
                        else if (n == 2004u) bracketed = b == 'h';
                        else if (n == 1007u) alternate_scroll = b == 'h';
                    }
                scan = Scan::Ground;
            } else if (b == 0x1b) {
                scan = Scan::Escape;
            } else if (csi.size() < 64) {
                csi.push_back(char(b));
            }
        }
    }

    [[nodiscard]] VTermScreenCell blank() const {
        VTermScreenCell c{};
        c.width = 1;
        vterm_state_get_default_colors(state, &c.fg, &c.bg);
        return c;
    }
    [[nodiscard]] long total_lines() const { return long(scrollback.size()) + rows(); }
    [[nodiscard]] long line_of(int row) const { return long(scrollback.size()) - long(offset) + row; }
    [[nodiscard]] VTermScreenCell raw(long line, long col) const {
        if (line < 0 || col < 0 || col >= cols() || line >= total_lines()) return blank();
        if (line < long(scrollback.size())) {
            const auto& l = scrollback[std::size_t(line)];
            return std::size_t(col) < l.size() ? l[std::size_t(col)] : blank();
        }
        VTermScreenCell c{};
        vterm_screen_get_cell(screen, VTermPos{int(line - long(scrollback.size())), int(col)}, &c);
        return c;
    }
    // Whether the screen line continues the one above (a soft wrap).
    [[nodiscard]] bool continues(long line) const {
        const long row = line - long(scrollback.size());
        if (row <= 0 || row >= rows()) return false;
        const auto* info = vterm_state_get_lineinfo(state, int(row));
        return info && info->continuation;
    }
    [[nodiscard]] Point point(int col, int row) const {
        return {line_of(std::clamp(row, 0, rows() - 1)), std::clamp(col, 0, cols() - 1)};
    }
    [[nodiscard]] bool separator(long line, long col) const {
        const auto c = raw(line, col).chars[0];
        return c == 0 || c == WIDE_SPACER || SEMANTIC_ESCAPE.find(char32_t(c)) != std::u32string_view::npos;
    }

    // The selected cells, first and last inclusive.
    [[nodiscard]] std::optional<std::pair<Point, Point>> range() const {
        if (!selection) return std::nullopt;
        auto [kind, a, b, as, bs] = *selection;
        if (b < a || (a == b && as == Side::Right && bs == Side::Left)) std::swap(a, b), std::swap(as, bs);
        switch (kind) {
        case SelectionKind::Lines: return std::pair{Point{a.line, 0}, Point{b.line, cols() - 1}};
        case SelectionKind::Semantic:
            if (!separator(a.line, a.col))
                while (a.col > 0 && !separator(a.line, a.col - 1)) --a.col;
            if (!separator(b.line, b.col))
                while (b.col + 1 < cols() && !separator(b.line, b.col + 1)) ++b.col;
            return std::pair{a, b};
        case SelectionKind::Simple:
            if (as == Side::Right && ++a.col >= cols()) a = {a.line + 1, 0};
            if (bs == Side::Left && --b.col < 0) b = {b.line - 1, cols() - 1};
            if (b < a) return std::nullopt;
            return std::pair{a, b};
        }
        return std::nullopt;
    }

    // Text of `line` from `first` to `last` (inclusive); trailing blanks trimmed when it reaches the line end.
    [[nodiscard]] std::string line_text(long line, long first, long last) const {
        std::string out;
        for (long col = first; col <= last; ++col) {
            const auto c = raw(line, col);
            if (c.chars[0] == WIDE_SPACER) continue;
            if (c.chars[0] == 0) out.push_back(' ');
            for (const auto ch : c.chars) {
                if (ch == 0) break;
                append_utf8(out, char32_t(ch));
            }
            if (c.width == 2) ++col;
        }
        if (last >= cols() - 1)
            while (!out.empty() && out.back() == ' ') out.pop_back();
        return out;
    }
};

Emulator::Emulator(Grid size) : impl_(std::make_unique<Impl>(size)) {}
Emulator::~Emulator() = default;

void Emulator::advance(std::string_view bytes) {
    impl_->scan_modes(bytes);
    if (!bytes.empty()) vterm_input_write(impl_->vt, bytes.data(), bytes.size());
}

Events Emulator::take_events() { return std::exchange(impl_->events, Events{}); }
Grid Emulator::size() const { return impl_->size; }

bool Emulator::resize(Grid size) {
    if (size == impl_->size) return false;
    impl_->size = size;
    impl_->selection.reset();
    vterm_set_size(impl_->vt, impl_->rows(), impl_->cols());
    impl_->offset = std::min(impl_->offset, impl_->scrollback.size());
    return true;
}

std::uint8_t Emulator::mode() const {
    const auto& i = *impl_;
    return std::uint8_t((i.app_cursor ? APP_CURSOR : 0) | (i.bracketed ? BRACKETED_PASTE : 0) | (i.alt_screen ? ALT_SCREEN : 0) |
                        (i.alternate_scroll ? ALTERNATE_SCROLL : 0) | (i.mouse != VTERM_PROP_MOUSE_NONE ? MOUSE : 0));
}

void Emulator::scroll(int lines) {
    auto& i = *impl_;
    const long max = i.alt_screen ? 0 : long(i.scrollback.size());
    long offset = long(i.offset);
    if (std::abs(lines) >= EDGE) offset = lines > 0 ? max : 0;
    else if (std::abs(lines) >= PAGE) offset += lines > 0 ? i.rows() : -i.rows();
    else offset += lines;
    i.offset = std::size_t(std::clamp(offset, 0L, max));
}

int Emulator::display_offset() const { return int(impl_->offset); }

void Emulator::select_start(SelectionKind kind, int col, int row, Side side) {
    const auto p = impl_->point(col, row);
    impl_->selection = Impl::Selection{kind, p, p, side, side};
}

void Emulator::select_update(int col, int row, Side side) {
    if (!impl_->selection) return;
    impl_->selection->end = impl_->point(col, row);
    impl_->selection->end_side = side;
}

std::optional<std::string> Emulator::selection_text() const {
    const auto r = impl_->range();
    if (!r) return std::nullopt;
    const auto [a, b] = *r;
    std::string out;
    for (long line = a.line; line <= b.line; ++line) {
        if (line > a.line && !impl_->continues(line)) out.push_back('\n');
        out += impl_->line_text(line, line == a.line ? a.col : 0, line == b.line ? b.col : impl_->cols() - 1);
    }
    return out.empty() ? std::nullopt : std::optional(out);
}

bool Emulator::is_selected(int col, int row) const {
    const auto r = impl_->range();
    const Impl::Point p{impl_->line_of(row), col};
    return r && r->first <= p && p <= r->second;
}

std::string Emulator::screen_text() const {
    std::string out;
    for (int row = 0; row < impl_->rows(); ++row) {
        if (row > 0) out.push_back('\n');
        out += impl_->line_text(impl_->line_of(row), 0, impl_->cols() - 1);
    }
    return out;
}

Cell Emulator::cell(int col, int row) const {
    const auto c = impl_->raw(impl_->line_of(row), col);
    Cell out;
    if (c.chars[0] != WIDE_SPACER)
        for (const auto ch : c.chars) {
            if (ch == 0) break;
            out.text.push_back(char32_t(ch));
        }
    const auto color = [](const VTermColor& v, CellColor::Kind dflt) {
        if ((dflt == CellColor::Kind::Foreground && VTERM_COLOR_IS_DEFAULT_FG(&v)) ||
            (dflt == CellColor::Kind::Background && VTERM_COLOR_IS_DEFAULT_BG(&v)))
            return CellColor{dflt, 0, {}};
        if (VTERM_COLOR_IS_INDEXED(&v)) return CellColor{CellColor::Kind::Indexed, v.indexed.idx, {}};
        return CellColor{CellColor::Kind::Rgb, 0, Rgb{v.rgb.red, v.rgb.green, v.rgb.blue}};
    };
    out.fg = color(c.fg, CellColor::Kind::Foreground);
    out.bg = color(c.bg, CellColor::Kind::Background);
    out.flags = std::uint8_t((c.attrs.bold ? BOLD : 0) | (c.attrs.italic ? ITALIC : 0) | (c.attrs.underline ? UNDERLINE : 0) |
                             (c.attrs.strike ? STRIKEOUT : 0) | (c.attrs.reverse ? INVERSE : 0) | (c.attrs.conceal ? HIDDEN : 0));
    out.width = c.width == 2 ? 2 : 1;
    return out;
}

Cursor Emulator::cursor() const {
    VTermPos pos{};
    vterm_state_get_cursorpos(impl_->state, &pos);
    Cursor c{pos.row + long(impl_->offset), std::max(pos.col, 0), CursorShape::Block};
    if (!impl_->cursor_visible) c.shape = CursorShape::Hidden;
    else if (impl_->cursor_shape == VTERM_PROP_CURSORSHAPE_UNDERLINE) c.shape = CursorShape::Underline;
    else if (impl_->cursor_shape == VTERM_PROP_CURSORSHAPE_BAR_LEFT) c.shape = CursorShape::Beam;
    return c;
}

const Colors& Emulator::colors() const { return impl_->overrides; }

// ---- keys ----------------------------------------------------------------------------------------

std::optional<KeyAction> key_action(Key key, std::uint8_t mods, std::string_view ch, std::string_view typed, std::uint8_t mode) {
    const bool shift = mods & SHIFT, ctrl = mods & CTRL, alt = mods & ALT;
#if defined(__APPLE__)
    const bool clip = (mods & LOGO) && !ctrl;
#else
    const bool clip = ctrl && shift && !alt;
#endif
    const auto is = [&](char c) { return key == Key::Char && ch.size() == 1 && (ch[0] | 0x20) == c; };
    if (clip && is('c')) return KeyAction{KeyAction::Kind::Copy};
    if (clip && is('v')) return KeyAction{KeyAction::Kind::Paste};
    if (shift && !ctrl && !alt) {
        if (key == Key::Insert) return KeyAction{KeyAction::Kind::Paste};
        const std::pair<Key, int> pane[] = {{Key::PageUp, PAGE}, {Key::PageDown, -PAGE}, {Key::Home, EDGE}, {Key::End, -EDGE}};
        for (const auto [k, lines] : pane)
            if (key == k) return KeyAction{KeyAction::Kind::Scroll, {}, lines};
    }
    // The xterm modifier parameter: 1 + shift + 2·alt + 4·ctrl.
    const unsigned param = 1U + (shift ? 1U : 0U) + (alt ? 2U : 0U) + (ctrl ? 4U : 0U);
    const auto letter = [&](bool ss3, char x) {
        return param == 1 ? std::string{'\x1b', ss3 ? 'O' : '[', x} : "\x1b[1;" + std::to_string(param) + x;
    };
    const auto with_alt = [&](std::string b) { return alt ? "\x1b" + b : b; };
    const auto tilde = [&](int n) {
        return "\x1b[" + std::to_string(n) + (param == 1 ? std::string() : ";" + std::to_string(param)) + "~";
    };
    static constexpr char CURSOR[] = "ABCDHF"; // Up Down Right Left Home End
    static constexpr char SS3[] = "PQRS";       // F1..F4
    static constexpr int TILDE[] = {15, 17, 18, 19, 20, 21, 23, 24, 2, 3, 5, 6}; // F5..F12 Insert Delete PageUp PageDown
    std::string out;
    switch (key) {
    case Key::Enter: out = with_alt("\r"); break;
    case Key::Backspace: out = with_alt(ctrl ? "\x08" : "\x7f"); break;
    case Key::Tab: out = shift ? "\x1b[Z" : with_alt("\t"); break;
    case Key::Escape: out = with_alt("\x1b"); break;
    case Key::Space: out = with_alt(ctrl ? std::string(1, '\0') : " "); break;
    case Key::Char: {
        std::optional<char> control;
        if (ch.size() == 1) {
            const char b = char(ch[0] | (ch[0] >= 'A' && ch[0] <= 'Z' ? 0x20 : 0));
            if (b >= 'a' && b <= 'z') control = char(b - 'a' + 1);
            const std::pair<std::string_view, char> table[] = {{"@ 2", 0},     {"[3", 0x1b},   {"\\4", 0x1c}, {"]5", 0x1d},
                                                               {"^6", 0x1e},   {"_-7", 0x1f},  {"?8", 0x7f}};
            for (const auto& [keys, byte] : table)
                if (keys.find(b) != std::string_view::npos) control = byte;
        }
        if (control && ctrl) out = with_alt(std::string(1, *control));
        else if (!typed.empty() || !ch.empty()) out = with_alt(std::string(typed.empty() ? ch : typed));
        else return std::nullopt;
        break;
    }
    default: {
        const int k = int(key);
        if (key >= Key::Up && key <= Key::End) out = letter((mode & APP_CURSOR) != 0, CURSOR[k - int(Key::Up)]);
        else if (key >= Key::F1 && key <= Key::F4) out = letter(true, SS3[k - int(Key::F1)]);
        else out = tilde(TILDE[k - int(Key::F5)]);
    }
    }
    return KeyAction{KeyAction::Kind::Send, std::move(out)};
}

std::string encode_paste(std::string_view text, std::uint8_t mode) {
    std::string out;
    if (mode & BRACKETED_PASTE) {
        out = "\x1b[200~";
        for (const char c : text)
            if (c != '\x1b') out.push_back(c);
        return out + "\x1b[201~";
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
        out.push_back(text[i] == '\n' ? '\r' : text[i]);
    }
    return out;
}

} // namespace loa::ui::term
