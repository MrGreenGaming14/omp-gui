// Documents: each format opens, pages, renders and answers its data queries.

#include "loa/surfaces/docs.hpp"
#include "support.hpp"

namespace docs = loa::surfaces::docs;
namespace json = loa::runtime::json;

namespace {

cs::Bytes read(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string query(const docs::Paged& doc, std::string_view q) {
    auto parsed = docs::DataQuery::from_json(*json::parse(q));
    REQUIRE(parsed);
    auto answer = doc.query(*parsed);
    if (!answer) return "<none>";
    if (!*answer) return "<error: " + answer->error().msg + ">";
    return json::dump(**answer);
}

} // namespace

TEST_CASE("office documents parse into pages and data") {
    auto dir = loa::runtime::TempDir::create();
    REQUIRE(dir);
    struct Case {
        const char* name;
        void (*write)(const std::filesystem::path&);
        docs::Format format;
        std::size_t pages;
        const char* query;
        std::vector<const char*> contains;
    };
    const Case cases[] = {
        {"docx text", test::write_docx, docs::Format::Docx, 1, R"({"kind":"text"})", {"Title\\nBold text\\nItem\\na\\tb"}},
        {"docx outline", test::write_docx, docs::Format::Docx, 1, R"({"kind":"outline"})", {R"("heading_level":1)", R"("bold":true)", R"("marker":"1.")"}},
        {"xlsx sheets", test::write_xlsx, docs::Format::Xlsx, 1, R"({"kind":"sheets"})", {R"("name":"Data")", R"("rows":2)", R"("columns":2)"}},
        {"xlsx cells", test::write_xlsx, docs::Format::Xlsx, 1, R"({"kind":"cells","range":"A1:B2"})",
         {R"("value":"Name")", R"("value":2.5)", "2023-03-15T00:00:00", R"("formula":"B1*2")"}},
        {"pptx slides", test::write_pptx, docs::Format::Pptx, 1, R"({"kind":"slides"})", {R"("title":"Hello")", R"("body":["World"])", R"("notes":"Say hi")"}},
        {"pptx has no sheets", test::write_pptx, docs::Format::Pptx, 1, R"({"kind":"sheets"})", {"<none>"}},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            const auto path = dir->path() / c.name;
            c.write(path);
            const auto bytes = read(path);
            CHECK(docs::sniff(bytes) == c.format);
            auto doc = docs::open_pages(c.format, bytes);
            REQUIRE_MESSAGE(doc, doc.error().msg);
            CHECK((*doc)->page_count() == c.pages);
            const auto answer = query(**doc, c.query);
            for (const auto* part : c.contains) CHECK_MESSAGE(answer.find(part) != std::string::npos, answer);
            auto page = (*doc)->render(0, 1.0F, docs::Fonts::none(), {});
            REQUIRE(page);
            CHECK(page->width > 0);
            CHECK(!(*doc)->render(5, 1.0F, docs::Fonts::none(), {}));
        }
    }
}

TEST_CASE("images, sniffing and broken files") {
    const auto png = *loa::surfaces::RgbaImage::filled(3, 2, {255, 0, 0, 255}).to_png();
    struct Case {
        const char* name;
        cs::Bytes bytes;
        std::optional<docs::Format> sniffed;
        bool opens;
    };
    const Case cases[] = {
        {"png", png, docs::Format::Png, true},
        {"pdf header only", {'%', 'P', 'D', 'F', '-', '1'}, docs::Format::Pdf, false},
        {"zip without office parts", {'P', 'K', 3, 4, 0, 0}, std::nullopt, false},
        {"text", {'h', 'i'}, std::nullopt, false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            CHECK(docs::sniff(c.bytes) == c.sniffed);
            auto doc = docs::open_pages(c.sniffed.value_or(docs::Format::Docx), c.bytes);
            CHECK(doc.has_value() == c.opens);
            if (doc) {
                auto page = (*doc)->render(0, 2.0F, docs::Fonts::none(), {});
                REQUIRE(page);
                CHECK(page->width == 6);
            }
        }
    }
}

TEST_CASE("data queries parse") {
    struct Case {
        const char* json;
        bool ok;
    };
    for (const auto& c : {Case{R"({"kind":"info"})", true}, Case{R"({"kind":"text","page":2})", true}, Case{R"({"kind":"cells"})", false},
                          Case{R"({"kind":"nope"})", false}, Case{R"({"page":1})", false}}) {
        CAPTURE(c.json);
        CHECK(docs::DataQuery::from_json(*json::parse(c.json)).has_value() == c.ok);
    }
}

TEST_CASE("the docs server opens files as surfaces") {
    auto dir = loa::runtime::TempDir::create();
    test::write_docx(dir->path() / "a.docx");
    docs::DocsServer server(docs::Fonts::none());
    auto surface = server.open_file_blocking(dir->path() / "a.docx");
    REQUIRE(surface);
    CHECK((*surface)->info().mode == cs::SurfaceMode::Document);
    CHECK((*surface)->info().name == "a.docx");
    auto info = (*surface)->answer(docs::DataQuery{"info", {}, {}, {}});
    REQUIRE(info);
    CHECK(json::dump(*info).find(R"("format":"docx")") != std::string::npos);
    CHECK(server.surface((*surface)->uri()));
    server.close((*surface)->uri());
    CHECK(!server.surface((*surface)->uri()));
    CHECK(server.open_file_blocking(dir->path() / "missing.docx").error().code == loa::Errc::io);
}
