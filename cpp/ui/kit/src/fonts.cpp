// Text metrics that match iced's (port of iced `LineHeight::Relative(1.3)` and cosmic-text's
// line layout).
//
// iced lays every line out in a box of 1.3 × the font size and centres the font's ascent +
// descent in it (cosmic-text `buffer.rs`: `centering_offset = (line_height - (ascent +
// descent)) / 2`). Qt has no line-height setting for widgets: a `QLabel`, a `QLineEdit` and a
// `QTextDocument` all size a line by the font's own ascent + descent + line gap. For Noto Sans
// that is 1.362 em, so every C++ line was taller than Rust's and its baseline lower.
//
// Rather than override the size hint of every text widget, the kit registers copies of the UI
// fonts whose vertical metrics (hhea, OS/2 typo and win) already are iced's line box: ascent +
// descent = 1.3 em, with the baseline where cosmic-text puts it. Glyph outlines are untouched.
// The copies are renamed ("Loa " + family) so they never shadow the system fonts.

#include "loa/ui/kit/qt.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include <QByteArray>
#include <QFont>
#include <QFontDatabase>
#include <QRawFont>
#include <QString>

namespace loa::ui::kit::qt {
namespace {

std::uint16_t u16(const QByteArray& b, qsizetype at) {
    return static_cast<std::uint16_t>((static_cast<std::uint8_t>(b[at]) << 8) | static_cast<std::uint8_t>(b[at + 1]));
}
std::uint32_t u32(const QByteArray& b, qsizetype at) {
    return (static_cast<std::uint32_t>(u16(b, at)) << 16) | u16(b, at + 2);
}
void put16(QByteArray& b, qsizetype at, int v) {
    b[at] = static_cast<char>((v >> 8) & 0xFF);
    b[at + 1] = static_cast<char>(v & 0xFF);
}
void put32(QByteArray& b, qsizetype at, std::uint32_t v) {
    put16(b, at, static_cast<int>(v >> 16));
    put16(b, at + 2, static_cast<int>(v & 0xFFFF));
}

struct Table {
    qsizetype record = 0; // offset of the table record in the directory
    qsizetype offset = 0;
    qsizetype length = 0;
};

std::optional<Table> table(const QByteArray& b, const char (&tag)[5]) {
    if (b.size() < 12) return std::nullopt;
    const int n = u16(b, 4);
    for (int i = 0; i < n; ++i) {
        const qsizetype rec = 12 + qsizetype{i} * 16;
        if (rec + 16 > b.size()) return std::nullopt;
        if (b.mid(rec, 4) != QByteArray(tag, 4)) continue;
        const Table t{rec, static_cast<qsizetype>(u32(b, rec + 8)), static_cast<qsizetype>(u32(b, rec + 12))};
        if (t.offset + t.length > b.size()) return std::nullopt;
        return t;
    }
    return std::nullopt;
}

// A `name` table whose family names (1, 4, 6, 16) carry `prefix`; typographic family and
// subfamily overrides (16, 17, 21, 22) other than 16 are kept, 16 is renamed too.
QByteArray renamed(const QByteArray& b, const Table& name, const QString& prefix) {
    const qsizetype base = name.offset;
    const int count = u16(b, base + 2);
    const qsizetype strings = base + u16(b, base + 4);
    struct Rec { int platform, encoding, language, id; QByteArray text; };
    std::vector<Rec> recs;
    for (int i = 0; i < count; ++i) {
        const qsizetype r = base + 6 + qsizetype{i} * 12;
        Rec rec{u16(b, r), u16(b, r + 2), u16(b, r + 4), u16(b, r + 6), b.mid(strings + u16(b, r + 10), u16(b, r + 8))};
        if (rec.id == 1 || rec.id == 4 || rec.id == 6 || rec.id == 16) {
            const QString p = rec.id == 6 ? QString(prefix).remove(QLatin1Char(' ')) + QLatin1Char('-') : prefix + QLatin1Char(' ');
            if (rec.platform == 1) {
                rec.text.prepend(p.toLatin1());
            } else {
                QByteArray wide;
                for (const QChar c : p) wide.append(static_cast<char>(c.unicode() >> 8)).append(static_cast<char>(c.unicode() & 0xFF));
                rec.text.prepend(wide);
            }
        }
        recs.push_back(std::move(rec));
    }
    QByteArray out(6 + static_cast<qsizetype>(recs.size()) * 12, '\0');
    put16(out, 0, 0);
    put16(out, 2, static_cast<int>(recs.size()));
    put16(out, 4, static_cast<int>(out.size()));
    QByteArray data;
    for (std::size_t i = 0; i < recs.size(); ++i) {
        const qsizetype r = 6 + static_cast<qsizetype>(i) * 12;
        put16(out, r, recs[i].platform);
        put16(out, r + 2, recs[i].encoding);
        put16(out, r + 4, recs[i].language);
        put16(out, r + 6, recs[i].id);
        put16(out, r + 8, static_cast<int>(recs[i].text.size()));
        put16(out, r + 10, static_cast<int>(data.size()));
        data += recs[i].text;
    }
    return out + data;
}

} // namespace

QByteArray line_box_font(const QByteArray& source, const QString& prefix, std::span<const float> sizes) {
    const auto head = table(source, "head");
    const auto hhea = table(source, "hhea");
    const auto os2 = table(source, "OS/2");
    const auto name = table(source, "name");
    if (!head || !hhea || !name || head->length < 20 || hhea->length < 10) return {};
    QByteArray b = source;
    const int upm = u16(b, head->offset + 18);
    if (upm == 0) return {};
    const auto ascent = static_cast<std::int16_t>(u16(b, hhea->offset + 4));
    const auto descent = -static_cast<std::int16_t>(u16(b, hhea->offset + 6));
    // cosmic-text centres ascent + descent in the line box.
    const int box = static_cast<int>(std::lround(LINE_HEIGHT * upm));
    const int centred = static_cast<int>(std::lround(ascent + (box - (ascent + descent)) / 2.0));
    // Qt rounds a line's ascent and descent to whole pixels separately, so a centred split can
    // make a line a pixel taller than iced's (Noto Sans at 14px: 14.5 + 3.7 → 15 + 4 = 19, not
    // 18.2). Within a twentieth of an em of the centre, take the split whose rounded line boxes at
    // `sizes` come closest to iced's, then the one nearest the centre. A split only counts when a
    // hundredth of an em either way rounds the same, so no size sits on a half-pixel edge.
    const auto error = [&](int a) {
        double worst = 0;
        double total = 0;
        for (const float s : sizes) {
            const double px = s / static_cast<double>(upm);
            const double err = std::abs(std::round(a * px) + std::round((box - a) * px) - box * px);
            worst = std::max(worst, err);
            total += err;
        }
        return std::pair{std::lround(worst * 100), std::lround(total * 100)};
    };
    const int margin = std::max(1, upm / 100);
    const auto cost = [&](int a) {
        const auto e = error(a);
        const bool stable = error(a - margin) == e && error(a + margin) == e;
        return std::tuple{!stable, e.first, e.second, std::abs(a - centred)};
    };
    int new_ascent = centred;
    for (int a = centred - upm / 20; a <= centred + upm / 20; ++a)
        if (cost(a) < cost(new_ascent)) new_ascent = a;
    const int new_descent = box - new_ascent;
    put16(b, hhea->offset + 4, new_ascent);
    put16(b, hhea->offset + 6, -new_descent);
    put16(b, hhea->offset + 8, 0);
    if (os2 && os2->length >= 78) {
        put16(b, os2->offset + 68, new_ascent);
        put16(b, os2->offset + 70, -new_descent);
        put16(b, os2->offset + 72, 0);
        put16(b, os2->offset + 74, new_ascent);
        put16(b, os2->offset + 76, new_descent);
    }
    // The renamed `name` table goes at the end; the directory points at it.
    while (b.size() % 4 != 0) b.append('\0');
    const QByteArray names = renamed(source, *name, prefix);
    put32(b, name->record + 8, static_cast<std::uint32_t>(b.size()));
    put32(b, name->record + 12, static_cast<std::uint32_t>(names.size()));
    b += names;
    while (b.size() % 4 != 0) b.append('\0');
    return b;
}

namespace {

// Every table a TrueType or CFF font may carry that shaping or rasterising reads.
constexpr const char* TAGS[] = {"BASE", "CFF ", "CFF2", "COLR", "CPAL", "DSIG", "GDEF", "GPOS", "GSUB", "HVAR", "JSTF",
                                "MATH", "MVAR", "OS/2", "STAT", "VORG", "VVAR", "avar", "cmap", "cvar", "cvt ", "fpgm",
                                "fvar", "gasp", "glyf", "gvar", "hdmx", "head", "hhea", "hmtx", "kern", "loca", "maxp",
                                "meta", "name", "post", "prep", "vhea", "vmtx"};

// The sfnt file of the face Qt resolves `font` to, rebuilt from its tables (Qt exposes tables,
// not files, so this works with every font backend).
QByteArray sfnt(const QRawFont& raw) {
    std::vector<std::pair<QByteArray, QByteArray>> tables;
    for (const char* tag : TAGS) {
        const QByteArray data = raw.fontTable(tag);
        if (!data.isEmpty()) tables.emplace_back(QByteArray(tag, 4), data);
    }
    if (tables.empty()) return {};
    const bool cff = std::ranges::any_of(tables, [](const auto& t) { return t.first == "CFF " || t.first == "CFF2"; });
    QByteArray out(12 + static_cast<qsizetype>(tables.size()) * 16, '\0');
    put32(out, 0, cff ? 0x4F54544FU : 0x00010000U);
    put16(out, 4, static_cast<int>(tables.size()));
    for (std::size_t i = 0; i < tables.size(); ++i) {
        const qsizetype rec = 12 + static_cast<qsizetype>(i) * 16;
        out.replace(rec, 4, tables[i].first);
        put32(out, rec + 8, static_cast<std::uint32_t>(out.size()));
        put32(out, rec + 12, static_cast<std::uint32_t>(tables[i].second.size()));
        out += tables[i].second;
        while (out.size() % 4 != 0) out.append('\0');
    }
    return out;
}

// Registers line-box copies of `base`'s family in each of its real styles; returns the family to
// use (the copy's, or the original when none could be made).
QString register_family(const QFont& base) {
    // The theme's text sizes: the copy is tuned to round to iced's line box at each of them.
    std::vector<float> sizes;
    for (const auto& [size, font] : theme::tokens()->text) sizes.push_back(size);
    QString registered;
    QString original;
    for (const bool bold : {false, true}) {
        for (const bool italic : {false, true}) {
            QFont f = base;
            f.setBold(bold);
            f.setItalic(italic);
            const QRawFont raw = QRawFont::fromFont(f);
            if (!raw.isValid()) continue;
            if (original.isEmpty()) original = raw.familyName();
            // Only faces the family really has; Qt synthesises the rest from them.
            if (raw.familyName() != original || (raw.weight() >= QFont::DemiBold) != bold ||
                (raw.style() != QFont::StyleNormal) != italic)
                continue;
            const QByteArray patched = line_box_font(sfnt(raw), QStringLiteral("Loa"), sizes);
            if (patched.isEmpty()) continue;
            const int id = QFontDatabase::addApplicationFontFromData(patched);
            if (id < 0) continue;
            if (const auto fams = QFontDatabase::applicationFontFamilies(id); !fams.isEmpty()) registered = fams.front();
        }
    }
    if (!registered.isEmpty()) return registered;
    return original.isEmpty() ? base.family() : original;
}

} // namespace

QString family(theme::Font f) {
    // iced's families: `default_font(Font::with_name("Noto Sans"))` in `loa-app` `main.rs`, and
    // `Font::MONOSPACE`, the system's monospace family.
    static const QString sans = register_family(QFont(QStringLiteral("Noto Sans")));
    static const QString mono = register_family(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    return f == theme::Font::Monospace ? mono : sans;
}

QFont family_font(theme::Font f, float size) {
    QFont font(family(f));
    if (f == theme::Font::Monospace) font.setStyleHint(QFont::Monospace);
    font.setPixelSize(std::max(1, static_cast<int>(std::lround(size))));
    // cosmic-text neither hints outlines nor rounds metrics to the pixel grid.
    font.setHintingPreference(QFont::PreferNoHinting);
    return font;
}

int line_height(theme::TextRole r) { return static_cast<int>(std::lround(LINE_HEIGHT * theme::text_size(r))); }

} // namespace loa::ui::kit::qt
