#include "session/prose.hpp"

#include <md4c.h>

#include "kit/theme.hpp"

namespace loa::ui {
namespace {

struct Html {
    std::string out;
    Prose& prose;
    bool in_code = false;
    std::string code;

    void escape(std::string_view s) {
        for (const char c : s) {
            if (c == '<') out += "&lt;";
            else if (c == '>') out += "&gt;";
            else if (c == '&') out += "&amp;";
            else if (c == '"') out += "&quot;";
            else out += c;
        }
    }
    static std::string attribute(const MD_ATTRIBUTE& a) { return a.text ? std::string(a.text, a.size) : std::string(); }
    static std::string level(void* detail) { return std::to_string(static_cast<MD_BLOCK_H_DETAIL*>(detail)->level); }

    void enter(MD_BLOCKTYPE type, void* detail) {
        switch (type) {
        // Rich text has no border-left: a quote is a two-cell table whose first cell is the bar.
        case MD_BLOCK_QUOTE: out += "<table cellspacing=\"0\" cellpadding=\"0\"><tr><td class=\"bar\" width=\"3\"></td><td class=\"quote\">"; break;
        case MD_BLOCK_UL: out += "<ul>"; break;
        case MD_BLOCK_OL: out += "<ol start=\"" + std::to_string(static_cast<MD_BLOCK_OL_DETAIL*>(detail)->start) + "\">"; break;
        case MD_BLOCK_LI: {
            const auto* d = static_cast<MD_BLOCK_LI_DETAIL*>(detail);
            out += "<li>";
            if (d->is_task) out += (d->task_mark == 'x' || d->task_mark == 'X') ? "\u2611 " : "\u2610 ";
            break;
        }
        case MD_BLOCK_HR: out += "<hr/>"; break;
        case MD_BLOCK_H: out += "<h" + level(detail) + ">"; break;
        case MD_BLOCK_CODE: in_code = true, code.clear(); break;
        case MD_BLOCK_P: out += "<p>"; break;
        case MD_BLOCK_TABLE: out += "<table border=\"1\" cellspacing=\"0\" cellpadding=\"4\">"; break;
        case MD_BLOCK_TR: out += "<tr>"; break;
        case MD_BLOCK_TH: out += "<th>"; break;
        case MD_BLOCK_TD: out += "<td>"; break;
        default: break;
        }
    }
    void leave(MD_BLOCKTYPE type, void* detail) {
        switch (type) {
        case MD_BLOCK_QUOTE: out += "</td></tr></table>"; break;
        case MD_BLOCK_UL: out += "</ul>"; break;
        case MD_BLOCK_OL: out += "</ol>"; break;
        case MD_BLOCK_LI: out += "</li>"; break;
        case MD_BLOCK_H: out += "</h" + level(detail) + ">"; break;
        case MD_BLOCK_CODE:
            in_code = false;
            if (code.ends_with('\n')) code.pop_back();
            out += "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"8\"><tr><td class=\"code\"><pre>";
            escape(code);
            out += "</pre></td></tr></table><p align=\"right\"><a href=\"copy:" + std::to_string(prose.code.size()) + "\">Copy</a></p>";
            prose.code.push_back(code);
            break;
        case MD_BLOCK_P: out += "</p>"; break;
        case MD_BLOCK_TABLE: out += "</table>"; break;
        case MD_BLOCK_TR: out += "</tr>"; break;
        case MD_BLOCK_TH: out += "</th>"; break;
        case MD_BLOCK_TD: out += "</td>"; break;
        default: break;
        }
    }
    void span(MD_SPANTYPE type, void* detail, bool open) {
        switch (type) {
        case MD_SPAN_STRONG: out += open ? "<b>" : "</b>"; break;
        case MD_SPAN_EM: out += open ? "<i>" : "</i>"; break;
        case MD_SPAN_DEL: out += open ? "<s>" : "</s>"; break;
        case MD_SPAN_CODE: out += open ? "<code>" : "</code>"; break;
        case MD_SPAN_A:
        case MD_SPAN_IMG:
            if (!open) return out += "</a>", void();
            out += "<a href=\"";
            escape(attribute(type == MD_SPAN_A ? static_cast<MD_SPAN_A_DETAIL*>(detail)->href
                                               : static_cast<MD_SPAN_IMG_DETAIL*>(detail)->src));
            out += "\">";
            break;
        default: break;
        }
    }
    void text(MD_TEXTTYPE type, std::string_view s) {
        if (in_code) return code.append(s), void();
        if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) out += "<br/>";
        else if (type == MD_TEXT_ENTITY) out += s;
        else if (type == MD_TEXT_NULLCHAR) out += "\uFFFD";
        else escape(s);
    }
};

} // namespace

Prose render_markdown(std::string_view source) {
    Prose prose;
    Html h{{}, prose};
    MD_PARSER parser{};
    parser.flags = MD_DIALECT_GITHUB | MD_FLAG_NOHTML;
    parser.enter_block = [](MD_BLOCKTYPE t, void* d, void* u) { return static_cast<Html*>(u)->enter(t, d), 0; };
    parser.leave_block = [](MD_BLOCKTYPE t, void* d, void* u) { return static_cast<Html*>(u)->leave(t, d), 0; };
    parser.enter_span = [](MD_SPANTYPE t, void* d, void* u) { return static_cast<Html*>(u)->span(t, d, true), 0; };
    parser.leave_span = [](MD_SPANTYPE t, void* d, void* u) { return static_cast<Html*>(u)->span(t, d, false), 0; };
    parser.text = [](MD_TEXTTYPE t, const MD_CHAR* s, MD_SIZE n, void* u) { return static_cast<Html*>(u)->text(t, {s, n}), 0; };
    md_parse(source.data(), MD_SIZE(source.size()), &parser, &h);
    const auto& t = theme();
    prose.html = QStringLiteral("<style>pre, code, td.code { font-family: monospace; background: %1; } a { color: %2; }"
                                " th { text-align: left; } td.quote { color: %3; padding-left: 8px; } td.bar { background: %4; }</style>")
                     .arg(t.color(Role::side).name(), t.color(Role::accent).name(), t.color(Role::text2).name(), t.color(Role::line).name()) +
                 QString::fromStdString(h.out);
    return prose;
}

} // namespace loa::ui
