#pragma once

// The Surfaces panel: browser tabs, documents, VMs and declared surfaces, drawn by the surface
// renderer. The protocol values and the live `Surface` transport are the contracts'; `port` holds
// what the app implements for decoding and document rendering.

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/surface.hpp"
#include "loa/view/version.hpp"

namespace loa::view::surface {

using loa::contracts::surface::Document;
using loa::contracts::surface::Encoding;
using loa::contracts::surface::Frame;
using loa::contracts::surface::FrameReceiver;
using loa::contracts::surface::Input;
using loa::contracts::surface::InputEvent;
using loa::contracts::surface::Modifiers;
using loa::contracts::surface::MouseButton;
using loa::contracts::surface::Rect;
using loa::contracts::surface::StreamInfo;
using loa::contracts::surface::Surface;
using loa::contracts::surface::SurfaceError;
using loa::contracts::surface::SurfaceInfo;
using loa::contracts::surface::SurfaceMode;
using loa::contracts::surface::SurfaceUri;
namespace input = loa::contracts::surface::input;

// Server name of the built-in document surfaces.
inline constexpr std::string_view DOCUMENT_SERVER = "docs";

// The browser executable, and whether Chrome's sandbox is on.
namespace browser_status {
LOA_VIEW_RECORD(Ready, std::filesystem::path executable; bool sandboxed = false);
LOA_VIEW_RECORD(Missing);
} // namespace browser_status

using BrowserStatus = std::variant<browser_status::Ready, browser_status::Missing>;

// Headless Chrome's JPEG screencast, or headed Chrome on an Xvfb display per tab, captured raw.
enum class Capture : std::uint8_t { Screencast, VirtualDisplay };

// `pending`: the running browser keeps the other capture until its tabs close.
LOA_VIEW_RECORD(CaptureStatus, Capture selected = Capture::Screencast;
                std::optional<std::string> virtual_display_missing = "not checked"; bool pending = false);

// `server` declares the surface, e.g. `vm` or an MCP server's name.
LOA_VIEW_RECORD(AvailableSurface, SurfaceInfo info; std::string server);

// Live video for network viewers; `encoder` is `std::nullopt` while encoders are tried.
LOA_VIEW_RECORD(VideoStatus, bool enabled = false; std::optional<StreamInfo> encoder; std::vector<std::string> hardware);

// `EncodingUnsupported`: the renderer can't decode `encoding` and asked for one of `supported`.
namespace intent {
LOA_VIEW_RECORD(OpenBrowser, std::string url);
LOA_VIEW_RECORD(OpenDocument, std::filesystem::path path);
LOA_VIEW_RECORD(OpenVm, std::string address; std::optional<std::string> password);
LOA_VIEW_RECORD(Open, SurfaceUri uri);
LOA_VIEW_RECORD(Close, SurfaceUri uri);
LOA_VIEW_RECORD(EncodingUnsupported, SurfaceUri uri; Encoding encoding = Encoding::Rgba; std::vector<Encoding> supported);
LOA_VIEW_RECORD(SetVideo, bool enabled = false);
LOA_VIEW_RECORD(SetCapture, Capture capture = Capture::Screencast);
} // namespace intent

using Intent = std::variant<intent::OpenBrowser, intent::OpenDocument, intent::OpenVm, intent::Open, intent::Close,
                            intent::EncodingUnsupported, intent::SetVideo, intent::SetCapture>;

} // namespace loa::view::surface

namespace loa::view::surface::port {

LOA_VIEW_RECORD(DecodeError, std::string message);

// One decoding strategy of a pixel tab.
class FrameDecoder {
  public:
    virtual ~FrameDecoder() = default;
    [[nodiscard]] virtual std::span<const Encoding> accepts() const = 0;
    // Applies `frame` onto the retained `width` x `height` RGBA `picture`; `false` when no picture yet.
    [[nodiscard]] virtual std::expected<bool, DecodeError> apply(const Frame& frame, std::span<std::uint8_t> picture,
                                                                 std::uint32_t width, std::uint32_t height) = 0;
    // Forgets reference pictures after lost frames; the next frame fed is a keyframe.
    virtual void reset() {}
};

using NewDecoder = std::function<std::unique_ptr<FrameDecoder>()>;

// `extra` (e.g. H.264) first, then the RGBA/PNG/JPEG `still` fallback.
struct Decoders {
    std::optional<NewDecoder> extra;
    NewDecoder still;
};

// Size of a page at zoom 1, in panel pixels.
LOA_VIEW_RECORD(PageSize, float width = 0; float height = 0);

// A rendered page: 8 bit RGBA, row major, no padding.
LOA_VIEW_RECORD(RgbaPage, std::uint32_t width = 0; std::uint32_t height = 0; std::vector<std::uint8_t> data);

// Straight RGBA colours of rendered pages: `rule` for table borders, header rules and picture
// placeholders, `grid` for sheet grid lines and slide table outlines.
using Rgba = std::array<std::uint8_t, 4>;
LOA_VIEW_RECORD(DocumentPalette, Rgba page{}; Rgba text{}; Rgba rule{}; Rgba grid{}; Rgba header{}; Rgba header_text{});

// A parsed paged document (PDF, sheet, DOCX, slides); pages count from 0.
class PagedDocument {
  public:
    virtual ~PagedDocument() = default;
    [[nodiscard]] virtual std::size_t page_count() const = 0;
    [[nodiscard]] virtual std::expected<PageSize, std::string> page_size(std::size_t index) const = 0;
    [[nodiscard]] virtual std::expected<RgbaPage, std::string> render(std::size_t index, float zoom,
                                                                      const DocumentPalette& palette) const = 0;
};

// A fetched document: an image shown from its bytes as they are, or a paged document.
namespace opened_document {
struct Image {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};
struct Paged {
    std::unique_ptr<PagedDocument> document;
};
} // namespace opened_document

using OpenedDocument = std::variant<opened_document::Image, opened_document::Paged>;

// Parses fetched documents for local rendering.
class DocumentRenderer {
  public:
    virtual ~DocumentRenderer() = default;
    // File extensions the picker lists, compared case insensitively.
    [[nodiscard]] virtual std::vector<std::string> extensions() const = 0;
    [[nodiscard]] virtual std::expected<OpenedDocument, std::string> open(const Document& document) const = 0;
};

} // namespace loa::view::surface::port
