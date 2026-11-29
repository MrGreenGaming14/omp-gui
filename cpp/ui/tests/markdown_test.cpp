#include <doctest/doctest.h>

#include <string>

#include "session/prose.hpp"

using namespace loa::ui;

TEST_CASE("render_markdown: blocks and spans") {
    struct Case {
        const char* source;
        const char* needle;
    };
    const Case cases[] = {
        {"# Title", "<h1>Title</h1>"},
        {"### Small", "<h3>Small</h3>"},
        {"**bold** and *it*", "<b>bold</b> and <i>it</i>"},
        {"~~gone~~", "<s>gone</s>"},
        {"`x < y`", "<code>x &lt; y</code>"},
        {"- a\n- b", "<ul><li>a</li><li>b</li></ul>"},
        {"3. c", "<ol start=\"3\">"},
        {"- [x] done\n- [ ] todo", "\u2611 done"},
        {"> quoted", "<td class=\"bar\" width=\"3\"></td><td class=\"quote\"><p>quoted</p></td>"},
        {"---", "<hr/>"},
        {"[link](https://e.org)", "<a href=\"https://e.org\">link</a>"},
        {"see https://e.org/x", "<a href=\"https://e.org/x\">"},
        {"| a | b |\n|---|---|\n| 1 | 2 |", "<td>1</td>"},
        {"one\ntwo", "one<br/>two"},
        {"<script>", "&lt;script&gt;"},
        {"&amp;", "&amp;"},
    };
    for (const auto& c : cases) {
        CAPTURE(c.source);
        const auto html = render_markdown(c.source).html.toStdString();
        CAPTURE(html);
        CHECK(html.find(c.needle) != std::string::npos);
    }
}

TEST_CASE("render_markdown: fenced code keeps the code and adds copy links in order") {
    const auto p = render_markdown("intro\n\n```cpp\nint a = 1 < 2;\n```\n\ntext\n\n```\nsecond\n```\n");
    REQUIRE(p.code.size() == 2);
    CHECK(p.code[0] == "int a = 1 < 2;");
    CHECK(p.code[1] == "second");
    const auto html = p.html.toStdString();
    CHECK(html.find("int a = 1 &lt; 2;") != std::string::npos);
    CHECK(html.find("copy:0") != std::string::npos);
    CHECK(html.find("copy:1") != std::string::npos);
    CHECK(html.find("copy:0") < html.find("copy:1"));
}

TEST_CASE("render_markdown: empty input") {
    const auto p = render_markdown("");
    CHECK(p.code.empty());
}
