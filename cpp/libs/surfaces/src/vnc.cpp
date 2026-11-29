#define OPENSSL_SUPPRESS_DEPRECATED
#include "loa/surfaces/vnc.hpp"

#include <openssl/crypto.h>
#include <openssl/des.h>
#include <zlib.h>

#include <asio.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/channel.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>

#include "loa/contracts/surface_channel.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/time.hpp"
#include "loa/surfaces/pixels.hpp"

namespace loa::surfaces::vnc {

using asio::ip::tcp;

namespace {

constexpr std::string_view LOG = "loa_surfaces::vnc";
constexpr std::size_t BPP = 4;
constexpr std::uint32_t MAX_ZRLE = 64U << 20U, MAX_STRING = 1U << 16U;
constexpr std::array<std::uint8_t, 16> PIXEL_FORMAT = {32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 0, 8, 16, 0, 0, 0};
constexpr std::array<std::int32_t, 7> ENCODINGS = {1, 16, 5, 2, 0, -239, -223}; // CopyRect ZRLE Hextile RRE Raw Cursor DesktopSize
constexpr std::uint32_t SHIFT_L = 0xffe1, CONTROL_L = 0xffe3, ALT_L = 0xffe9, SUPER_L = 0xffeb, RETURN = 0xff0d, TAB = 0xff09, BACKSPACE = 0xff08;

// Thrown inside the protocol coroutines and caught at their edges.
struct Failure {
    Error error;
};
[[noreturn]] void raise(Errc code, std::string msg) { throw Failure{Error(code, std::move(msg))}; }
[[noreturn]] void protocol(std::string msg) { raise(Errc::protocol, "RFB protocol error: " + std::move(msg)); }
std::string rect_str(Rect r) { return std::format("{}x{}+{}+{}", r.width, r.height, r.x, r.y); }

// ---- client messages ----------------------------------------------------------------------

void be16(Bytes& b, std::uint16_t v) { b.insert(b.end(), {std::uint8_t(v >> 8U), std::uint8_t(v)}); }
void be32(Bytes& b, std::uint32_t v) { b.insert(b.end(), {std::uint8_t(v >> 24U), std::uint8_t(v >> 16U), std::uint8_t(v >> 8U), std::uint8_t(v)}); }
void put_key(Bytes& b, bool down, std::uint32_t sym) {
    b.insert(b.end(), {4, std::uint8_t(down), 0, 0});
    be32(b, sym);
}
void put_pointer(Bytes& b, std::uint8_t mask, std::uint16_t x, std::uint16_t y) {
    b.insert(b.end(), {5, mask});
    be16(b, x);
    be16(b, y);
}
void put_update_request(Bytes& b, bool incremental, std::uint32_t w, std::uint32_t h) {
    b.insert(b.end(), {3, std::uint8_t(incremental), 0, 0, 0, 0});
    be16(b, std::uint16_t(w));
    be16(b, std::uint16_t(h));
}

// ---- keysyms ------------------------------------------------------------------------------

constexpr std::array<std::pair<std::string_view, std::uint32_t>, 29> NAMED = {{
    {"Backspace", BACKSPACE}, {"Tab", TAB}, {"Clear", 0xff0b}, {"Enter", RETURN}, {"Pause", 0xff13}, {"ScrollLock", 0xff14},
    {"Escape", 0xff1b}, {"Home", 0xff50}, {"ArrowLeft", 0xff51}, {"ArrowUp", 0xff52}, {"ArrowRight", 0xff53}, {"ArrowDown", 0xff54},
    {"PageUp", 0xff55}, {"PageDown", 0xff56}, {"End", 0xff57}, {"Select", 0xff60}, {"PrintScreen", 0xff61}, {"Execute", 0xff62},
    {"Insert", 0xff63}, {"Undo", 0xff65}, {"Redo", 0xff66}, {"ContextMenu", 0xff67}, {"Find", 0xff68}, {"Cancel", 0xff69},
    {"Help", 0xff6a}, {"NumLock", 0xff7f}, {"CapsLock", 0xffe5}, {"AltGraph", 0xfe03}, {"Delete", 0xffff},
}};
struct Modifier {
    std::string_view key;
    std::uint32_t left, right;
};
constexpr std::array<Modifier, 4> MODIFIERS = {{{"Shift", SHIFT_L, 0xffe2}, {"Control", CONTROL_L, 0xffe4}, {"Alt", ALT_L, 0xffea}, {"Meta", SUPER_L, 0xffec}}};
constexpr std::array<std::pair<std::string_view, std::uint32_t>, 8> KEYPAD = {
    {{"Enter", 0xff8d}, {"*", 0xffaa}, {"+", 0xffab}, {",", 0xffac}, {"-", 0xffad}, {".", 0xffae}, {"/", 0xffaf}, {"=", 0xffbd}}};

std::u32string utf32(std::string_view s) { // invalid sequences become U+FFFD
    std::u32string out;
    for (std::size_t i = 0; i < s.size();) {
        const auto b = std::uint8_t(s[i]);
        const std::size_t len = b < 0x80 ? 1 : (b & 0xE0U) == 0xC0 ? 2 : (b & 0xF0U) == 0xE0 ? 3 : (b & 0xF8U) == 0xF0 ? 4 : 0;
        char32_t c = len == 1 ? b : len == 2 ? b & 0x1FU : len == 3 ? b & 0x0FU : b & 0x07U;
        std::size_t n = 1;
        for (; n < len && i + n < s.size() && (std::uint8_t(s[i + n]) & 0xC0U) == 0x80; ++n) c = (c << 6U) | (std::uint8_t(s[i + n]) & 0x3FU);
        static constexpr char32_t MIN[] = {0, 0, 0x80, 0x800, 0x10000};
        const bool ok = len != 0 && n == len && c >= MIN[len] && c <= 0x10FFFF && (c < 0xD800 || c > 0xDFFF);
        out.push_back(ok ? c : U'\uFFFD');
        i += ok ? len : std::max<std::size_t>(1, len == 0 ? 1 : n);
    }
    return out;
}
std::optional<std::uint32_t> char_keysym(char32_t c) {
    const auto cp = std::uint32_t(c);
    if (c == U'\n' || c == U'\r') return RETURN;
    if (c == U'\t') return TAB;
    if (c == U'\b') return BACKSPACE;
    if ((cp >= 0x20 && cp <= 0x7e) || (cp >= 0xa0 && cp <= 0xff)) return cp;
    if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) return std::nullopt;
    return 0x0100'0000 + cp;
}

// ---- input --------------------------------------------------------------------------------

// Pointer and modifier state of one connection, turned into RFB key and pointer events.
class InputState {
  public:
    InputState(std::uint16_t x = 0, std::uint16_t y = 0) : x_(x), y_(y) {}
    void reset() { *this = InputState{x_, y_}; }

    Result<void> encode(const cs::Input& input, std::uint32_t w, std::uint32_t h, float step, Bytes& buf) {
        const cs::Modifiers* wanted = nullptr;
        if (const auto* b = std::get_if<cs::input::MouseButton>(&input)) wanted = &b->modifiers;
        if (const auto* s = std::get_if<cs::input::Scroll>(&input)) wanted = &s->modifiers;
        if (const auto* k = std::get_if<cs::input::Key>(&input); k && !std::ranges::contains(MODIFIERS, k->key, &Modifier::key)) wanted = &k->modifiers;
        std::vector<std::uint32_t> extra; // modifiers the event needs but are not held
        if (wanted) {
            if (wanted->shift && !held_.shift) extra.push_back(SHIFT_L);
            if (wanted->ctrl && !held_.ctrl) extra.push_back(CONTROL_L);
            if (wanted->alt && !held_.alt) extra.push_back(ALT_L);
            if (wanted->meta && !held_.meta) extra.push_back(SUPER_L);
        }
        for (auto sym : extra) put_key(buf, true, sym);
        if (auto r = std::visit([&](const auto& in) { return event(in, w, h, step, buf); }, input); !r) return r;
        for (auto it = extra.rbegin(); it != extra.rend(); ++it) put_key(buf, false, *it);
        return {};
    }

  private:

    Result<void> event(const cs::input::MouseMove& m, std::uint32_t w, std::uint32_t h, float, Bytes& buf) { return pointer(buf, m.x, m.y, w, h); }
    Result<void> event(const cs::input::MouseButton& b, std::uint32_t w, std::uint32_t h, float, Bytes& buf) {
        static constexpr std::uint8_t BITS[] = {1, 2, 4, 0x80, 0};
        const auto bit = BITS[std::size_t(b.button)];
        if (bit == 0) return fail(Errc::unsupported, "RFB pointer events have no forward button");
        buttons_ = b.pressed ? std::uint8_t(buttons_ | bit) : std::uint8_t(buttons_ & ~bit);
        return pointer(buf, b.x, b.y, w, h);
    }
    Result<void> event(const cs::input::Scroll& s, std::uint32_t w, std::uint32_t h, float step, Bytes& buf) {
        (void)pointer(buf, s.x, s.y, w, h);
        wheel(buf, clicks(scroll_y_, s.dy, step), 1U << 4U, 1U << 3U);
        wheel(buf, clicks(scroll_x_, s.dx, step), 1U << 6U, 1U << 5U);
        return {};
    }
    Result<void> event(const cs::input::Key& k, std::uint32_t, std::uint32_t, float, Bytes& buf) {
        const auto sym = keysym(k.key, k.code);
        if (!sym) return fail(Errc::invalid_argument, "no X11 keysym for key " + k.key);
        bool* held[] = {&held_.shift, &held_.ctrl, &held_.alt, &held_.meta};
        for (std::size_t i = 0; i < MODIFIERS.size(); ++i)
            if (k.key == MODIFIERS[i].key) *held[i] = k.pressed;
        put_key(buf, k.pressed, *sym);
        return {};
    }
    Result<void> event(const cs::input::Text& t, std::uint32_t, std::uint32_t, float, Bytes& buf) {
        const std::u32string chars = utf32(t.text);
        for (std::size_t i = 0; i < chars.size(); ++i) {
            if (chars[i] == U'\r' && i + 1 < chars.size() && chars[i + 1] == U'\n') continue;
            const auto sym = char_keysym(chars[i]);
            if (!sym) return fail(Errc::invalid_argument, std::format("no X11 keysym for U+{:04X}", std::uint32_t(chars[i])));
            put_key(buf, true, *sym);
            put_key(buf, false, *sym);
        }
        return {};
    }
    Result<void> event(const cs::input::Resize&, std::uint32_t, std::uint32_t, float, Bytes&) { return {}; }

    Result<void> pointer(Bytes& buf, float x, float y, std::uint32_t w, std::uint32_t h) {
        const auto coord = [](float v, std::uint32_t size) {
            const auto max = float(std::min<std::uint32_t>(size == 0 ? 0 : size - 1, 0xFFFF));
            return std::isnan(v) ? std::uint16_t(0) : std::uint16_t(std::clamp(v, 0.0F, max));
        };
        x_ = coord(x, w);
        y_ = coord(y, h);
        put_pointer(buf, buttons_, x_, y_);
        return {};
    }
    static std::int32_t clicks(float& acc, float delta, float step) {
        if (!std::isfinite(delta) || step <= 0.0F) return 0;
        acc += delta;
        const float n = std::trunc(acc / step);
        acc -= n * step;
        return std::isnan(n) ? 0 : std::int32_t(std::clamp(n, -2147483648.0F, 2147483520.0F));
    }
    void wheel(Bytes& buf, std::int32_t n, std::uint8_t positive, std::uint8_t negative) const {
        const std::uint8_t bit = n > 0 ? positive : negative;
        for (std::uint32_t i = 0, count = n < 0 ? 0U - std::uint32_t(n) : std::uint32_t(n); i < count; ++i) {
            put_pointer(buf, std::uint8_t(buttons_ | bit), x_, y_);
            put_pointer(buf, buttons_, x_, y_);
        }
    }

    std::uint8_t buttons_ = 0;
    std::uint16_t x_ = 0, y_ = 0;
    cs::Modifiers held_;
    float scroll_x_ = 0, scroll_y_ = 0;
};

// ---- reading ------------------------------------------------------------------------------

class Reader {
  public:
    explicit Reader(std::shared_ptr<tcp::socket> sock) : sock_(std::move(sock)), buf_(1U << 16U) {}

    asio::awaitable<void> read_exact(std::span<std::uint8_t> out) {
        for (std::size_t done = 0; done < out.size();) {
            if (pos_ == end_) co_await refill();
            const std::size_t n = std::min(end_ - pos_, out.size() - done);
            std::memcpy(out.data() + done, buf_.data() + pos_, n);
            pos_ += n;
            done += n;
        }
    }
    asio::awaitable<std::uint8_t> u8() {
        if (pos_ == end_) co_await refill();
        co_return buf_[pos_++];
    }
    asio::awaitable<std::uint16_t> u16() {
        std::array<std::uint8_t, 2> b{};
        co_await read_exact(b);
        co_return std::uint16_t(b[0] << 8U | b[1]);
    }
    asio::awaitable<std::uint32_t> u32() {
        std::array<std::uint8_t, 4> b{};
        co_await read_exact(b);
        co_return std::uint32_t(b[0]) << 24U | std::uint32_t(b[1]) << 16U | std::uint32_t(b[2]) << 8U | b[3];
    }
    asio::awaitable<void> skip(std::uint64_t len) {
        while (len > 0) {
            if (pos_ == end_) co_await refill();
            const auto n = std::size_t(std::min<std::uint64_t>(end_ - pos_, len));
            pos_ += n;
            len -= n;
        }
    }
    asio::awaitable<Rect> rect() {
        Rect r;
        r.x = co_await u16();
        r.y = co_await u16();
        r.width = co_await u16();
        r.height = co_await u16();
        co_return r;
    }
    asio::awaitable<std::string> string() {
        const std::uint32_t len = co_await u32();
        if (len > MAX_STRING) protocol(std::format("string of {} bytes", len));
        std::string s(len, '\0');
        co_await read_exact({reinterpret_cast<std::uint8_t*>(s.data()), s.size()});
        co_return s;
    }
    asio::awaitable<void> opaque(std::span<std::uint8_t> px) { // pixels as `R G B x`, made opaque
        co_await read_exact(px);
        for (std::size_t i = 3; i < px.size(); i += BPP) px[i] = 255;
    }
    asio::awaitable<Pixel> pixel() {
        Pixel p{};
        co_await opaque(p);
        co_return p;
    }

  private:
    asio::awaitable<void> refill() {
        auto [ec, n] = co_await sock_->async_read_some(asio::buffer(buf_), asio::as_tuple(asio::use_awaitable));
        if (ec || n == 0) raise(Errc::io, ec && ec != asio::error::eof ? ec.message() : "early eof");
        pos_ = 0;
        end_ = n;
    }
    std::shared_ptr<tcp::socket> sock_;
    Bytes buf_;
    std::size_t pos_ = 0, end_ = 0;
};

// ---- decoding -----------------------------------------------------------------------------

// ZRLE tile data after inflating; CPIXELs are `R G B`.
struct TileData {
    std::span<const std::uint8_t> rest;
    std::span<const std::uint8_t> take(std::size_t n) {
        if (rest.size() < n) protocol("ZRLE data ends inside a tile");
        auto head = rest.first(n);
        rest = rest.subspan(n);
        return head;
    }
    std::uint8_t u8() { return take(1)[0]; }
    Pixel cpixel() {
        const auto p = take(3);
        return {p[0], p[1], p[2], 255};
    }
    std::size_t run() {
        std::size_t len = 1;
        for (std::uint8_t b = 255; b == 255;) len += (b = u8());
        return len;
    }
};

void zrle_tile(TileData& rd, RgbaImage& out, Rect tile) {
    const std::size_t tw = tile.width, count = tw * tile.height;
    const auto put = [&](std::size_t i, const Pixel& px) {
        std::memcpy(out.data.data() + ((tile.y + i / tw) * std::size_t(out.width) + tile.x + i % tw) * BPP, px.data(), BPP);
    };
    std::array<Pixel, 127> palette{};
    const std::uint8_t sub = rd.u8();
    const std::size_t size = sub <= 16 ? sub : sub - 128U;
    if (sub >= 2 && (sub <= 16 || sub >= 128))
        for (std::size_t i = 0; i < size; ++i) palette[i] = rd.cpixel();
    const auto index = [&](std::size_t i) -> const Pixel& {
        if (i >= size) protocol(std::format("ZRLE palette index {}", i));
        return palette[i];
    };
    if (sub == 0) {
        for (std::size_t i = 0; i < count; ++i) put(i, rd.cpixel());
    } else if (sub == 1) {
        const Pixel px = rd.cpixel();
        for (std::size_t i = 0; i < count; ++i) put(i, px);
    } else if (sub <= 16) {
        const std::size_t bits = size == 2 ? 1 : size <= 4 ? 2 : 4;
        for (std::size_t y = 0; y < tile.height; ++y) {
            const auto row = rd.take((tw * bits + 7) / 8);
            for (std::size_t x = 0, bit = 0; x < tw; ++x, bit += bits)
                put(y * tw + x, index((row[bit / 8] >> (8 - bits - bit % 8)) & ((1U << bits) - 1)));
        }
    } else if (sub == 128 || sub >= 130) {
        for (std::size_t i = 0; i < count;) {
            Pixel px{};
            std::size_t run = 1;
            if (size == 0) {
                px = rd.cpixel();
                run = rd.run();
            } else {
                const std::uint8_t b = rd.u8();
                px = index(b & 0x7FU);
                if (b & 0x80U) run = rd.run();
            }
            if (i + run > count) protocol("ZRLE run past the end of a tile");
            for (std::size_t j = i; j < i + run; ++j) put(j, px);
            i += run;
        }
    } else {
        protocol(std::format("ZRLE subencoding {}", sub));
    }
}

struct Inflater {
    z_stream z{};
    Inflater() { inflateInit(&z); }
    ~Inflater() { inflateEnd(&z); }
    void inflate(std::span<const std::uint8_t> in, Bytes& out) {
        std::size_t used = 0;
        out.resize(std::max<std::size_t>(out.capacity(), std::max<std::size_t>(in.size() * 4, 4096)));
        z.next_in = const_cast<Bytef*>(in.data());
        z.avail_in = uInt(in.size());
        for (;;) {
            if (used == out.size()) out.resize(out.size() * 2);
            z.next_out = out.data() + used;
            z.avail_out = uInt(out.size() - used);
            const uInt in_before = z.avail_in;
            const std::size_t out_before = used;
            const int status = ::inflate(&z, Z_SYNC_FLUSH);
            used = out.size() - z.avail_out;
            if (status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR) raise(Errc::corrupt, std::string("zlib: ") + (z.msg ? z.msg : "inflate failed"));
            const bool room = used < out.size();
            if (status == Z_STREAM_END || (z.avail_in == 0 && room)) break;
            if (z.avail_in == in_before && used == out_before && room) protocol("ZRLE zlib stream stalled");
        }
        out.resize(used);
    }
};

void check_inside(Rect s, std::uint32_t w, std::uint32_t h, std::string_view what) {
    if (!region_fits(s, w, h)) protocol(std::format("{} subrectangle {} outside {}x{}", what, rect_str(s), w, h));
}

// One connection's decoder state: pixels of the current rectangle land in `out`.
struct Decoder {
    RgbaImage out;
    Inflater zlib;
    Bytes zin, zout;

    void reset(Rect r) { out = RgbaImage::make(r.width, r.height); }

    asio::awaitable<void> rre(Reader& rd, Rect r) {
        reset(r);
        const std::uint32_t count = co_await rd.u32();
        out.fill(out.full(), co_await rd.pixel());
        for (std::uint32_t i = 0; i < count; ++i) {
            const Pixel px = co_await rd.pixel();
            const Rect s = co_await rd.rect();
            check_inside(s, r.width, r.height, "RRE");
            out.fill(s, px);
        }
    }
    asio::awaitable<void> hextile(Reader& rd, Rect r) {
        reset(r);
        Pixel bg{0, 0, 0, 255}, fg{0, 0, 0, 255};
        for (std::uint32_t ty = 0; ty < r.height; ty += 16)
            for (std::uint32_t tx = 0; tx < r.width; tx += 16) {
                const Rect tile{tx, ty, std::min(r.width - tx, 16U), std::min(r.height - ty, 16U)};
                const std::uint8_t flags = co_await rd.u8();
                if (flags & 1U) { // raw
                    for (std::uint32_t y = tile.y; y < tile.y + tile.height; ++y)
                        co_await rd.opaque(std::span(out.data).subspan((std::size_t(y) * r.width + tile.x) * BPP, std::size_t(tile.width) * BPP));
                    continue;
                }
                if (flags & 2U) bg = co_await rd.pixel();
                if (flags & 4U) fg = co_await rd.pixel();
                out.fill(tile, bg);
                if (!(flags & 8U)) continue;
                for (std::uint8_t i = 0, n = co_await rd.u8(); i < n; ++i) {
                    const Pixel px = (flags & 16U) ? co_await rd.pixel() : fg;
                    const std::uint8_t xy = co_await rd.u8(), wh = co_await rd.u8();
                    const Rect s{std::uint32_t(xy >> 4U), std::uint32_t(xy & 0xFU), std::uint32_t(wh >> 4U) + 1, std::uint32_t(wh & 0xFU) + 1};
                    check_inside(s, tile.width, tile.height, "Hextile");
                    out.fill(Rect{tile.x + s.x, tile.y + s.y, s.width, s.height}, px);
                }
            }
    }
    asio::awaitable<void> zrle(Reader& rd, Rect r) {
        const std::uint32_t len = co_await rd.u32();
        if (len > MAX_ZRLE) protocol(std::format("ZRLE rectangle of {} bytes", len));
        zin.assign(len, 0);
        co_await rd.read_exact(zin);
        zlib.inflate(zin, zout);
        reset(r);
        TileData td{zout};
        for (std::uint32_t ty = 0; ty < r.height; ty += 64)
            for (std::uint32_t tx = 0; tx < r.width; tx += 64) zrle_tile(td, out, {tx, ty, std::min(r.width - tx, 64U), std::min(r.height - ty, 64U)});
    }
    asio::awaitable<Cursor> cursor(Reader& rd, Rect r) { // pixels, then a row-padded 1 bit mask
        reset(r);
        co_await rd.opaque(out.data);
        const std::size_t row = (std::size_t(r.width) + 7) / 8;
        Bytes mask(row * r.height);
        co_await rd.read_exact(mask);
        for (std::size_t i = 0; i < std::size_t(r.width) * r.height; ++i) {
            const std::size_t x = i % r.width, y = i / r.width;
            out.data[i * BPP + 3] = (mask[y * row + x / 8] & (0x80U >> (x % 8))) ? 255 : 0;
        }
        co_return Cursor{r.x, r.y, r.width, r.height, std::move(out.data)};
    }
};

// ---- handshake ----------------------------------------------------------------------------

std::uint8_t reverse_bits(std::uint8_t b) {
    b = std::uint8_t((b & 0xF0U) >> 4U | (b & 0x0FU) << 4U);
    b = std::uint8_t((b & 0xCCU) >> 2U | (b & 0x33U) << 2U);
    return std::uint8_t((b & 0xAAU) >> 1U | (b & 0x55U) << 1U);
}

using Write = std::function<asio::awaitable<void>(std::span<const std::uint8_t>)>;

struct ServerInit {
    std::uint16_t width = 0, height = 0;
    std::string name;
};

asio::awaitable<void> security_result(Reader& rd, std::uint32_t version) {
    if (co_await rd.u32() == 0) co_return;
    raise(Errc::auth, "authentication failed: " + (version == 8 ? co_await rd.string() : std::string("the server rejected the credentials")));
}

// Negotiates None or VNC auth, then sends ClientInit, the pixel format, encodings and a full update request.
asio::awaitable<ServerInit> handshake(Reader& rd, const Write& write, const std::string& endpoint, const Passwords& passwords, bool shared) {
    std::array<std::uint8_t, 12> banner{};
    co_await rd.read_exact(banner);
    const auto version = parse_version(banner);
    if (!version) throw Failure{version.error()};
    const std::string answer = std::format("RFB 003.{:03}\n", *version);
    co_await write({reinterpret_cast<const std::uint8_t*>(answer.data()), answer.size()});
    std::uint32_t security = 0;
    if (*version == 3) {
        security = co_await rd.u32();
        if (security == 0) raise(Errc::rejected, "the server refused the connection: " + co_await rd.string());
    } else {
        const std::uint8_t count = co_await rd.u8();
        if (count == 0) raise(Errc::rejected, "the server refused the connection: " + co_await rd.string());
        Bytes types(count);
        co_await rd.read_exact(types);
        security = std::ranges::contains(types, 1) ? 1 : std::ranges::contains(types, 2) ? 2 : 0;
        if (security == 0) raise(Errc::unsupported, "no supported RFB security type");
        co_await write(std::array{std::uint8_t(security)});
    }
    if (security == 1) {
        if (*version == 8) co_await security_result(rd, *version);
    } else if (security == 2) {
        std::array<std::uint8_t, 16> challenge{};
        co_await rd.read_exact(challenge);
        auto password = passwords ? passwords(endpoint) : std::nullopt;
        if (!password) raise(Errc::auth, "no password available for endpoint " + endpoint);
        const auto response = vnc_response({reinterpret_cast<const std::uint8_t*>(password->data()), password->size()}, challenge);
        OPENSSL_cleanse(password->data(), password->size());
        co_await write(response);
        co_await security_result(rd, *version);
    } else {
        raise(Errc::unsupported, std::format("unsupported RFB security type {}", security));
    }
    co_await write(std::array{std::uint8_t(shared)});
    ServerInit init;
    init.width = co_await rd.u16();
    init.height = co_await rd.u16();
    co_await rd.skip(16); // the server's pixel format; ours follows
    init.name = co_await rd.string();
    Bytes setup{0, 0, 0, 0};
    setup.insert(setup.end(), PIXEL_FORMAT.begin(), PIXEL_FORMAT.end());
    setup.insert(setup.end(), {2, 0});
    be16(setup, std::uint16_t(ENCODINGS.size()));
    for (auto e : ENCODINGS) be32(setup, std::uint32_t(e));
    put_update_request(setup, false, init.width, init.height);
    co_await write(setup);
    co_return init;
}

std::string io_message(const asio::error_code& ec) { return ec == asio::error::eof ? "early eof" : ec.message(); }

} // namespace

Result<std::uint32_t> parse_version(std::span<const std::uint8_t> banner) {
    const std::string_view raw(reinterpret_cast<const char*>(banner.data()), banner.size());
    const auto bad = fail(Errc::protocol, "bad RFB version banner '" + std::string(raw.substr(0, raw.find('\n'))) + "'");
    if (!raw.starts_with("RFB ") || !raw.ends_with('\n')) return bad;
    const std::string_view rest = raw.substr(4, raw.size() - 5);
    const auto dot = rest.find('.');
    if (dot == std::string_view::npos) return bad;
    const auto number = [](std::string_view s) -> std::optional<std::uint32_t> {
        std::uint32_t v = 0;
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
        if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
        return v;
    };
    const auto major = number(rest.substr(0, dot)), minor = number(rest.substr(dot + 1));
    if (!major || !minor || *major != 3 || *minor < 3) return bad;
    return *minor >= 8 ? 8U : *minor == 7 ? 7U : 3U;
}

std::array<std::uint8_t, 16> vnc_response(std::span<const std::uint8_t> password, const std::array<std::uint8_t, 16>& challenge) {
    DES_cblock key{};
    for (std::size_t i = 0; i < std::min<std::size_t>(8, password.size()); ++i) key[i] = reverse_bits(password[i]);
    DES_key_schedule schedule;
    DES_set_key_unchecked(&key, &schedule);
    std::array<std::uint8_t, 16> out = challenge;
    for (std::size_t at = 0; at < out.size(); at += 8) {
        DES_cblock in, block;
        std::memcpy(in, out.data() + at, 8);
        DES_ecb_encrypt(&in, &block, &schedule, DES_ENCRYPT);
        std::memcpy(out.data() + at, block, 8);
    }
    OPENSSL_cleanse(key, sizeof key);
    OPENSSL_cleanse(&schedule, sizeof schedule);
    return out;
}

std::optional<std::uint32_t> keysym(std::string_view key, std::string_view code) {
    if (code.starts_with("Numpad")) {
        for (const auto& [k, sym] : KEYPAD)
            if (k == key) return sym;
        if (key.size() == 1 && key[0] >= '0' && key[0] <= '9') return 0xffb0 + std::uint32_t(key[0] - '0');
    }
    const std::u32string chars = utf32(key);
    if (chars.size() == 1) return char_keysym(chars[0]);
    for (const auto& [k, sym] : NAMED)
        if (k == key) return sym;
    for (const auto& m : MODIFIERS)
        if (m.key == key) return code.ends_with("Right") ? m.right : m.left;
    std::uint32_t n = 0;
    if (!key.starts_with('F')) return std::nullopt;
    const auto [end, ec] = std::from_chars(key.data() + 1, key.data() + key.size(), n);
    if (key.size() < 2 || ec != std::errc{} || end != key.data() + key.size() || n < 1 || n > 35) return std::nullopt;
    return 0xffbe + n - 1;
}

// ---- the surface --------------------------------------------------------------------------

struct RfbSurface::Shared : std::enable_shared_from_this<Shared> {
    Shared(const asio::any_io_executor& ex, cs::SurfaceUri uri, Endpoint endpoint, Passwords passwords, Options options)
        : uri(std::move(uri)), endpoint(std::move(endpoint)), passwords(std::move(passwords)), options(options), strand(asio::make_strand(ex)),
          feed(ex, std::max<std::size_t>(options.frame_capacity, 1)), write_lock(strand, 1), backoff(strand) {}

    cs::SurfaceUri uri;
    Endpoint endpoint;
    Passwords passwords;
    Options options;
    asio::strand<asio::any_io_executor> strand;
    mutable std::mutex mutex; // guards fb, desktop, input_seq, cursor
    RgbaImage fb;
    std::string desktop;
    std::uint64_t input_seq = 0;
    std::shared_ptr<const Cursor> cursor;
    FrameFeed feed;
    // On the strand:
    std::shared_ptr<tcp::socket> socket, pending;
    InputState input;
    std::uint64_t last_input_seq = 0;
    Bytes buf;
    asio::experimental::channel<void(asio::error_code)> write_lock;
    std::atomic<std::uint64_t> requested_input_seq{0};
    asio::steady_timer backoff;
    bool stopped = false;

    std::pair<std::uint32_t, std::uint32_t> size() const {
        std::lock_guard lock(mutex);
        return {fb.width, fb.height};
    }

    void stop() {
        stopped = true;
        if (socket) socket->close();
        if (pending) pending->close();
        backoff.cancel();
    }

    // Connects and handshakes within the connect timeout.
    asio::awaitable<Result<std::unique_ptr<Reader>>> establish() {
        using namespace asio::experimental::awaitable_operators;
        auto sock = pending = std::make_shared<tcp::socket>(strand);
        auto reader = std::make_unique<Reader>(sock);
        asio::steady_timer timer(strand, options.connect_timeout);
        auto outcome = co_await (attempt(sock, *reader) || timer.async_wait(asio::as_tuple(asio::use_awaitable)));
        pending.reset();
        if (outcome.index() == 1) {
            sock->close();
            co_return fail(Errc::timeout, "connecting to " + endpoint.address + " timed out");
        }
        auto init = std::get<0>(std::move(outcome));
        if (!init || stopped) {
            sock->close();
            if (!init) co_return std::unexpected(std::move(init).error());
            co_return fail(Errc::closed, "the surface closed");
        }
        {
            std::lock_guard lock(mutex);
            if (fb.width != init->width || fb.height != init->height) fb = RgbaImage::filled(init->width, init->height, {0, 0, 0, 255});
            desktop = std::move(init->name);
        }
        socket = sock;
        input.reset();
        requested_input_seq = last_input_seq;
        co_return std::move(reader);
    }

    asio::awaitable<Result<ServerInit>> attempt(std::shared_ptr<tcp::socket> sock, Reader& reader) {
        try {
            const std::string& address = endpoint.address;
            const auto colon = address.rfind(':');
            if (colon == std::string::npos) raise(Errc::invalid_argument, "invalid socket address " + address);
            std::string host = address.substr(0, colon);
            if (host.starts_with('[') && host.ends_with(']')) host = host.substr(1, host.size() - 2);
            tcp::resolver resolver(strand);
            auto [rec, endpoints] = co_await resolver.async_resolve(host, address.substr(colon + 1), asio::as_tuple(asio::use_awaitable));
            if (rec) raise(Errc::io, io_message(rec));
            auto [cec, _] = co_await asio::async_connect(*sock, endpoints, asio::as_tuple(asio::use_awaitable));
            if (cec) raise(Errc::io, io_message(cec));
            sock->set_option(tcp::no_delay(true));
            const Write write = [sock](std::span<const std::uint8_t> bytes) -> asio::awaitable<void> {
                auto [ec, n] = co_await asio::async_write(*sock, asio::buffer(bytes), asio::as_tuple(asio::use_awaitable));
                if (ec) raise(Errc::io, io_message(ec));
            };
            co_return co_await handshake(reader, write, endpoint.name, passwords, options.shared);
        } catch (Failure& f) {
            co_return std::unexpected(std::move(f.error));
        }
    }

    // Reads until the connection drops, then reconnects with exponential backoff.
    asio::awaitable<void> supervise(std::unique_ptr<Reader> reader) {
        for (;;) {
            const Error error = co_await read_messages(*reader);
            runtime::log::debug(LOG, std::format("RFB connection lost: endpoint={} error={}", endpoint.name, error.msg));
            if (socket) socket->close();
            socket.reset();
            for (auto delay = options.backoff_initial;; delay = std::min(delay * 2, options.backoff_max)) {
                if (stopped) co_return;
                backoff.expires_after(delay);
                co_await backoff.async_wait(asio::as_tuple(asio::use_awaitable));
                if (stopped) co_return;
                auto next = co_await establish();
                if (next) {
                    reader = std::move(*next);
                    break;
                }
                runtime::log::debug(LOG, std::format("RFB reconnect failed: endpoint={} error={}", endpoint.name, next.error().msg));
            }
        }
    }

    asio::awaitable<Error> read_messages(Reader& rd) {
        Decoder dec;
        bool full = true;
        try {
            for (;;) {
                switch (const std::uint8_t type = co_await rd.u8()) {
                case 0:
                    co_await read_update(rd, dec, full);
                    if (auto w = co_await write(nullptr); !w) throw Failure{w.error()};
                    break;
                case 1: // colour map
                    co_await rd.skip(3);
                    co_await rd.skip(std::uint64_t(co_await rd.u16()) * 6);
                    break;
                case 2: break; // bell
                case 3: // cut text
                    co_await rd.skip(3);
                    co_await rd.skip(co_await rd.u32());
                    break;
                default: protocol(std::format("unknown server message type {}", type));
                }
            }
        } catch (Failure& f) {
            co_return std::move(f.error);
        }
    }

    asio::awaitable<void> read_update(Reader& rd, Decoder& dec, bool& full) {
        co_await rd.skip(1);
        const std::uint16_t count = co_await rd.u16();
        const std::uint64_t seq = requested_input_seq;
        auto [w, h] = size();
        std::optional<Rect> dirty;
        for (std::uint16_t n = 0; n < count; ++n) {
            const Rect r = co_await rd.rect();
            const auto encoding = std::int32_t(co_await rd.u32());
            if (!std::ranges::contains(ENCODINGS, encoding)) protocol(std::format("unrequested encoding {}", encoding));
            if (encoding >= 0 && !region_fits(r, w, h)) protocol(std::format("rectangle {} outside {}x{}", rect_str(r), w, h));
            if (encoding == -223) { // DesktopSize
                std::tie(w, h) = std::pair{r.width, r.height};
                std::lock_guard lock(mutex);
                fb = RgbaImage::filled(w, h, {0, 0, 0, 255});
                full = true;
                dirty.reset();
                continue;
            }
            if (encoding == -239) {
                auto c = std::make_shared<const Cursor>(co_await dec.cursor(rd, r));
                std::lock_guard lock(mutex);
                cursor = std::move(c);
                continue;
            }
            if (encoding == 1) { // CopyRect
                const std::uint32_t sx = co_await rd.u16(), sy = co_await rd.u16();
                if (!region_fits({sx, sy, r.width, r.height}, w, h)) protocol(std::format("CopyRect source {},{} outside", sx, sy));
                std::lock_guard lock(mutex);
                fb.copy_rect(sx, sy, r);
            } else {
                if (encoding == 0) {
                    dec.reset(r);
                    co_await rd.opaque(dec.out.data);
                } else if (encoding == 2) {
                    co_await dec.rre(rd, r);
                } else if (encoding == 5) {
                    co_await dec.hextile(rd, r);
                } else {
                    co_await dec.zrle(rd, r);
                }
                std::lock_guard lock(mutex);
                if (auto b = fb.blit(r, dec.out.data); !b) protocol(b.error().msg);
            }
            if (r.width > 0 && r.height > 0) {
                if (!dirty) dirty = r;
                const auto right = std::max(dirty->x + dirty->width, r.x + r.width), bottom = std::max(dirty->y + dirty->height, r.y + r.height);
                dirty->x = std::min(dirty->x, r.x);
                dirty->y = std::min(dirty->y, r.y);
                dirty->width = right - dirty->x;
                dirty->height = bottom - dirty->y;
            }
        }
        std::lock_guard lock(mutex);
        input_seq = seq;
        if (full) dirty = fb.full();
        if (dirty) send(*dirty);
        full = false;
    }

    void send(Rect region) { // under `mutex`
        if (fb.width == 0 || fb.height == 0) return;
        feed.publish(cs::Frame{0, runtime::time::now_us(), input_seq, fb.width, fb.height, region, cs::Encoding::Rgba, region == fb.full(), fb.crop(region)});
    }

    // Sends `event` (if any) and an incremental update request, one writer at a time.
    asio::awaitable<Result<void>> write(const cs::InputEvent* event) {
        const auto [w, h] = size();
        co_await write_lock.async_send(asio::error_code{}, asio::as_tuple(asio::use_awaitable));
        struct Unlock {
            asio::experimental::channel<void(asio::error_code)>& lock;
            ~Unlock() { lock.try_receive([](asio::error_code) {}); }
        } unlock{write_lock};
        const auto sock = socket;
        if (!sock) co_return fail(Errc::closed, "not connected, reconnecting");
        buf.clear();
        if (event) {
            if (auto r = input.encode(event->input, w, h, options.scroll_step, buf); !r) co_return r;
            if (buf.empty()) co_return Result<void>{};
        }
        put_update_request(buf, true, w, h);
        auto [ec, n] = co_await asio::async_write(*sock, asio::buffer(buf), asio::as_tuple(asio::use_awaitable));
        if (ec) co_return fail(Errc::io, io_message(ec));
        if (event) last_input_seq = event->seq;
        requested_input_seq = last_input_seq;
        co_return Result<void>{};
    }
};

contracts::Awaitable<Result<std::shared_ptr<RfbSurface>>> RfbSurface::connect(cs::SurfaceUri uri, Endpoint endpoint, Passwords passwords, Options options) {
    auto shared = std::make_shared<Shared>(co_await asio::this_coro::executor, std::move(uri), std::move(endpoint), std::move(passwords), options);
    auto reader = co_await asio::co_spawn(shared->strand, shared->establish(), asio::use_awaitable);
    if (!reader) co_return std::unexpected(std::move(reader).error());
    asio::co_spawn(shared->strand, [](std::shared_ptr<Shared> s, std::unique_ptr<Reader> r) -> asio::awaitable<void> {
        co_await s->supervise(std::move(r));
    }(shared, std::move(*reader)), asio::detached);
    co_return std::shared_ptr<RfbSurface>(new RfbSurface(std::move(shared)));
}

RfbSurface::~RfbSurface() {
    asio::post(shared_->strand, [s = shared_] { s->stop(); });
}

std::shared_ptr<const Cursor> RfbSurface::cursor() const {
    std::lock_guard lock(shared_->mutex);
    return shared_->cursor;
}

cs::SurfaceInfo RfbSurface::info() const {
    std::lock_guard lock(shared_->mutex);
    return {shared_->uri, shared_->desktop.empty() ? shared_->endpoint.name : shared_->desktop, shared_->fb.width, shared_->fb.height,
            cs::SurfaceMode::Pixel, std::nullopt};
}

cs::Result<std::shared_ptr<cs::FrameReceiver>> RfbSurface::frames() { return shared_->feed.subscribe(); }

contracts::Awaitable<cs::Result<void>> RfbSurface::request_keyframe() {
    std::lock_guard lock(shared_->mutex);
    shared_->send(shared_->fb.full());
    co_return cs::Result<void>{};
}

contracts::Awaitable<cs::Result<void>> RfbSurface::input(cs::InputEvent event) {
    auto s = shared_;
    auto r = co_await asio::co_spawn(s->strand, [](std::shared_ptr<Shared> s, cs::InputEvent e) -> asio::awaitable<Result<void>> {
        co_return co_await s->write(&e);
    }(s, std::move(event)), asio::use_awaitable);
    if (!r) co_return std::unexpected(cs::SurfaceError::backend(r.error().msg));
    co_return cs::Result<void>{};
}

contracts::Awaitable<cs::Result<cs::Document>> RfbSurface::document() {
    co_return std::unexpected(cs::SurfaceError::mode(shared_->uri, cs::SurfaceMode::Pixel));
}

contracts::Awaitable<cs::Result<cs::Bytes>> RfbSurface::screenshot() {
    RgbaImage fb;
    {
        std::lock_guard lock(shared_->mutex);
        fb = shared_->fb;
    }
    auto png = fb.to_png();
    if (!png) co_return std::unexpected(cs::SurfaceError::backend(png.error().msg));
    co_return std::move(*png);
}

// ---- the server ---------------------------------------------------------------------------

std::shared_ptr<RfbSurface> RfbServer::live(const std::string& name) {
    std::lock_guard lock(mutex_);
    const auto it = open_.find(name);
    return it == open_.end() ? nullptr : it->second.lock();
}

cs::Result<cs::SurfaceUri> RfbServer::add_endpoint(Endpoint endpoint) {
    auto uri = cs::SurfaceUri::make(SERVER_NAME, endpoint.name);
    if (!uri) return uri;
    std::lock_guard lock(mutex_);
    const auto it = std::ranges::find(endpoints_, endpoint.name, &Endpoint::name);
    if (it == endpoints_.end()) {
        endpoints_.push_back(std::move(endpoint));
    } else if (*it != endpoint) {
        open_.erase(endpoint.name);
        *it = std::move(endpoint);
    }
    return uri;
}

contracts::Awaitable<cs::Result<std::shared_ptr<RfbSurface>>> RfbServer::open_rfb(cs::SurfaceUri uri) {
    std::optional<Endpoint> found;
    {
        std::lock_guard lock(mutex_);
        const auto it = std::ranges::find(endpoints_, uri.name(), &Endpoint::name);
        if (uri.server() == SERVER_NAME && it != endpoints_.end()) found = *it;
    }
    if (!found) co_return std::unexpected(cs::SurfaceError::not_found(uri));
    if (auto surface = live(found->name)) co_return surface;
    const std::string name = found->name;
    auto surface = co_await RfbSurface::connect(uri, std::move(*found), passwords_, options_);
    if (!surface) co_return std::unexpected(cs::SurfaceError::backend(surface.error().msg));
    std::lock_guard lock(mutex_);
    if (const auto it = open_.find(name); it != open_.end())
        if (auto existing = it->second.lock()) co_return existing;
    open_.insert_or_assign(name, *surface);
    co_return std::move(*surface);
}

contracts::Awaitable<cs::Result<std::vector<cs::SurfaceInfo>>> RfbServer::list() {
    std::vector<Endpoint> endpoints;
    {
        std::lock_guard lock(mutex_);
        endpoints = endpoints_;
    }
    std::vector<cs::SurfaceInfo> out;
    for (const auto& e : endpoints) {
        if (auto surface = live(e.name)) {
            out.push_back(surface->info());
            continue;
        }
        auto uri = cs::SurfaceUri::make(SERVER_NAME, e.name);
        if (!uri) co_return std::unexpected(uri.error());
        out.push_back({std::move(*uri), e.name, 0, 0, cs::SurfaceMode::Pixel, std::nullopt});
    }
    co_return out;
}

contracts::Awaitable<cs::Result<std::shared_ptr<cs::Surface>>> RfbServer::open(const cs::SurfaceUri& uri) {
    auto surface = co_await open_rfb(uri);
    if (!surface) co_return std::unexpected(surface.error());
    co_return std::shared_ptr<cs::Surface>(std::move(*surface));
}

} // namespace loa::surfaces::vnc
