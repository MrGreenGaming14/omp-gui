#pragma once

// Shared fixtures of the surfaces tests: a coroutine runner, a scripted pixel/document surface and
// an OOXML corpus written in-test.

#include <doctest/doctest.h>
#include <minizip/zip.h>

#include <asio.hpp>

#include <chrono>
#include <fstream>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

#include "loa/contracts/surface_channel.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/surfaces/pixels.hpp"

namespace cs = loa::contracts::surface;

namespace test {

// Runs `body` on a fresh io_context; fails if it takes over 20 s.
inline void run(std::function<asio::awaitable<void>()> body) {
    asio::io_context io;
    std::exception_ptr error;
    bool finished = false;
    asio::co_spawn(io, std::move(body), [&](std::exception_ptr e) {
        error = e;
        finished = true;
        io.stop();
    });
    io.run_for(std::chrono::seconds(20));
    REQUIRE(finished);
    if (error) std::rethrow_exception(error);
}

inline cs::SurfaceUri uri(const std::string& server, const std::string& name) { return *cs::SurfaceUri::make(server, name); }

// A scripted surface: frames are published by the test, inputs and keyframe requests recorded.
class FakeSurface final : public cs::Surface {
  public:
    FakeSurface(const asio::any_io_executor& ex, cs::SurfaceInfo info, std::optional<cs::Document> doc = {})
        : info_(std::move(info)), doc_(std::move(doc)), sender(ex, 64) {}
    cs::SurfaceInfo info() const override { return info_; }
    cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override { return sender.subscribe(); }
    loa::contracts::Awaitable<cs::Result<void>> request_keyframe() override {
        ++keyframes;
        co_return cs::Result<void>{};
    }
    loa::contracts::Awaitable<cs::Result<void>> input(cs::InputEvent e) override {
        std::lock_guard lock(mutex);
        inputs.push_back(std::move(e));
        co_return cs::Result<void>{};
    }
    loa::contracts::Awaitable<cs::Result<cs::Document>> document() override {
        if (!doc_) co_return std::unexpected(cs::SurfaceError::mode(info_.uri, info_.mode));
        co_return *doc_;
    }
    loa::contracts::Awaitable<cs::Result<cs::Bytes>> screenshot() override { co_return cs::Bytes{}; }

    cs::SurfaceInfo info_;
    std::optional<cs::Document> doc_;
    cs::FrameSender sender;
    std::atomic<int> keyframes{0};
    std::mutex mutex;
    std::vector<cs::InputEvent> inputs;
};

inline cs::Frame frame(std::uint64_t seq, cs::Encoding enc, bool key, std::size_t len, std::uint32_t w = 64, std::uint32_t h = 32) {
    cs::Bytes data(len);
    for (std::size_t i = 0; i < len; ++i) data[i] = std::uint8_t(i * 31 + seq);
    return {seq, seq * 16'667, 0, w, h, {0, 0, w, h}, enc, key, std::move(data)};
}

// A zip archive of `parts` written to `path`.
inline void write_zip(const std::filesystem::path& path, const std::map<std::string, std::string>& parts) {
    zipFile zip = zipOpen(path.string().c_str(), APPEND_STATUS_CREATE);
    REQUIRE(zip);
    for (const auto& [name, body] : parts) {
        zip_fileinfo info{};
        zipOpenNewFileInZip(zip, name.c_str(), &info, nullptr, 0, nullptr, 0, nullptr, Z_DEFLATED, Z_DEFAULT_COMPRESSION);
        zipWriteInFileInZip(zip, body.data(), unsigned(body.size()));
        zipCloseFileInZip(zip);
    }
    zipClose(zip, nullptr);
}

inline const std::string RELS_NS = R"(xmlns="http://schemas.openxmlformats.org/package/2006/relationships")";
inline const std::string OFFICE_REL = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/";

inline std::string rels(const std::vector<std::array<std::string, 3>>& rows) { // {id, type, target}
    std::string out = "<Relationships " + RELS_NS + ">";
    for (const auto& [id, type, target] : rows) out += R"(<Relationship Id=")" + id + R"(" Type=")" + OFFICE_REL + type + R"(" Target=")" + target + R"("/>)";
    return out + "</Relationships>";
}

// A minimal DOCX: a heading, a bold run, a numbered list item and a 2x2 table.
inline void write_docx(const std::filesystem::path& path) {
    const std::string w = R"(xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main")";
    write_zip(path, {
        {"[Content_Types].xml", R"(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"/>)"},
        {"_rels/.rels", rels({{"r1", "officeDocument", "word/document.xml"}})},
        {"word/_rels/document.xml.rels", rels({{"r1", "styles", "styles.xml"}, {"r2", "numbering", "numbering.xml"}})},
        {"word/styles.xml", "<w:styles " + w + R"(><w:style w:styleId="H1"><w:name w:val="heading 1"/></w:style></w:styles>)"},
        {"word/numbering.xml", "<w:numbering " + w + R"(><w:abstractNum w:abstractNumId="0"><w:lvl w:ilvl="0"><w:start w:val="1"/>)"
                               R"(<w:numFmt w:val="decimal"/><w:lvlText w:val="%1."/></w:lvl></w:abstractNum>)"
                               R"(<w:num w:numId="1"><w:abstractNumId w:val="0"/></w:num></w:numbering>)"},
        {"word/document.xml", "<w:document " + w + R"(><w:body>)"
                              R"(<w:p><w:pPr><w:pStyle w:val="H1"/></w:pPr><w:r><w:t>Title</w:t></w:r></w:p>)"
                              R"(<w:p><w:r><w:rPr><w:b/></w:rPr><w:t>Bold</w:t></w:r><w:r><w:t xml:space="preserve"> text</w:t></w:r></w:p>)"
                              R"(<w:p><w:pPr><w:numPr><w:ilvl w:val="0"/><w:numId w:val="1"/></w:numPr></w:pPr><w:r><w:t>Item</w:t></w:r></w:p>)"
                              R"(<w:tbl><w:tr><w:tc><w:p><w:r><w:t>a</w:t></w:r></w:p></w:tc><w:tc><w:p><w:r><w:t>b</w:t></w:r></w:p></w:tc></w:tr></w:tbl>)"
                              R"(</w:body></w:document>)"},
    });
}

// A minimal XLSX: sheet "Data" with a string, a number, a date and a formula.
inline void write_xlsx(const std::filesystem::path& path) {
    const std::string ns = R"(xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships")";
    write_zip(path, {
        {"_rels/.rels", rels({{"r1", "officeDocument", "xl/workbook.xml"}})},
        {"xl/_rels/workbook.xml.rels", rels({{"rId1", "worksheet", "worksheets/sheet1.xml"}})},
        {"xl/workbook.xml", "<workbook " + ns + R"(><sheets><sheet name="Data" sheetId="1" r:id="rId1"/></sheets></workbook>)"},
        {"xl/sharedStrings.xml", "<sst " + ns + "><si><t>Name</t></si></sst>"},
        {"xl/styles.xml", "<styleSheet " + ns + R"(><cellXfs><xf numFmtId="0"/><xf numFmtId="14"/></cellXfs></styleSheet>)"},
        {"xl/worksheets/sheet1.xml", "<worksheet " + ns + R"(><sheetData><row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1"><v>2.5</v></c></row>)"
                                     R"(<row r="2"><c r="A2" s="1"><v>45000</v></c><c r="B2"><f>B1*2</f><v>5</v></c></row></sheetData></worksheet>)"},
    });
}

// A minimal PPTX: one slide with a title, a body paragraph and notes.
inline void write_pptx(const std::filesystem::path& path) {
    const std::string ns = R"(xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main" xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships")";
    const auto shape = [](const std::string& ph, const std::string& text) {
        return R"(<p:sp><p:nvSpPr><p:cNvPr id="1" name=")" + ph + R"("/><p:cNvSpPr/><p:nvPr><p:ph type=")" + ph +
               R"("/></p:nvPr></p:nvSpPr><p:spPr><a:xfrm><a:off x="12700" y="12700"/><a:ext cx="2540000" cy="635000"/></a:xfrm></p:spPr>)"
               R"(<p:txBody><a:p><a:r><a:t>)" + text + "</a:t></a:r></a:p></p:txBody></p:sp>";
    };
    write_zip(path, {
        {"_rels/.rels", rels({{"r1", "officeDocument", "ppt/presentation.xml"}})},
        {"ppt/_rels/presentation.xml.rels", rels({{"rId2", "slide", "slides/slide1.xml"}})},
        {"ppt/presentation.xml", "<p:presentation " + ns + R"(><p:sldIdLst><p:sldId id="256" r:id="rId2"/></p:sldIdLst>)"
                                 R"(<p:sldSz cx="9144000" cy="6858000"/></p:presentation>)"},
        {"ppt/slides/_rels/slide1.xml.rels", rels({{"rId1", "notesSlide", "../notesSlides/notesSlide1.xml"}})},
        {"ppt/slides/slide1.xml", "<p:sld " + ns + "><p:cSld><p:spTree>" + shape("title", "Hello") + shape("body", "World") + "</p:spTree></p:cSld></p:sld>"},
        {"ppt/notesSlides/notesSlide1.xml", "<p:notes " + ns + "><p:cSld><p:spTree>" + shape("body", "Say hi") + "</p:spTree></p:cSld></p:notes>"},
    });
}

} // namespace test
