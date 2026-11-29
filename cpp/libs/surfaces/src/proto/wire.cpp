#include <algorithm>
#include <format>

#include <zlib.h>

#include "codec.hpp"
#include "loa/runtime/proto.hpp"

namespace loa::surfaces::proto {

namespace cs = loa::contracts::surface;

namespace {

constexpr std::int32_t WIRE_PIXEL = 1, WIRE_DOCUMENT = 2, WIRE_HEVC = 5, WIRE_FORWARD = 5;

std::uint32_t modifiers_to_wire(cs::Modifiers m) noexcept {
    return static_cast<std::uint32_t>(m.shift) | static_cast<std::uint32_t>(m.ctrl) << 1U |
           static_cast<std::uint32_t>(m.alt) << 2U | static_cast<std::uint32_t>(m.meta) << 3U;
}

cs::Modifiers modifiers_from_wire(std::uint32_t bits) noexcept {
    auto on = [bits](unsigned bit) { return (bits & (1U << bit)) != 0; };
    return {.shift = on(0), .ctrl = on(1), .alt = on(2), .meta = on(3)};
}

} // namespace

std::int32_t encoding_to_wire(cs::Encoding value) noexcept { return static_cast<std::int32_t>(value) + 1; }

std::optional<cs::Encoding> encoding_from_wire(std::int32_t value) noexcept {
    if (value < 1 || value > WIRE_HEVC) return std::nullopt;
    return static_cast<cs::Encoding>(value - 1);
}

bool is_video(cs::Encoding encoding) noexcept {
    return encoding == cs::Encoding::H264 || encoding == cs::Encoding::Hevc;
}

void stream_info_to_wire(pb::StreamInfoMsg& out, const cs::StreamInfo& stream) {
    out.set_encoding(encoding_to_wire(stream.encoding));
    out.set_encoder(stream.encoder);
    out.set_hardware(stream.hardware);
}

std::optional<cs::StreamInfo> stream_info_from_wire(const pb::StreamInfoMsg& msg) {
    auto encoding = encoding_from_wire(msg.encoding());
    if (!encoding) return std::nullopt;
    return cs::StreamInfo{.encoding = *encoding, .encoder = msg.encoder(), .hardware = msg.hardware()};
}

void surface_info_to_wire(pb::SurfaceInfoMsg& out, const cs::SurfaceInfo& info) {
    out.set_uri(info.uri.as_str());
    out.set_name(info.name);
    out.set_width(info.width);
    out.set_height(info.height);
    out.set_mode(info.mode == cs::SurfaceMode::Pixel ? WIRE_PIXEL : WIRE_DOCUMENT);
    if (info.mime) out.set_mime(*info.mime);
}

Result<cs::SurfaceInfo> surface_info_from_wire(const pb::SurfaceInfoMsg& msg) {
    if (msg.mode() != WIRE_PIXEL && msg.mode() != WIRE_DOCUMENT)
        return std::unexpected(ProtoError::protocol(std::format("unknown surface mode {}", msg.mode())));
    auto uri = cs::SurfaceUri::parse(msg.uri());
    if (!uri) return std::unexpected(ProtoError(uri.error()));
    return cs::SurfaceInfo{.uri = std::move(*uri),
                           .name = msg.name(),
                           .width = msg.width(),
                           .height = msg.height(),
                           .mode = msg.mode() == WIRE_PIXEL ? cs::SurfaceMode::Pixel : cs::SurfaceMode::Document,
                           .mime = msg.has_mime() ? std::optional(msg.mime()) : std::nullopt};
}

void frame_header(pb::FrameHeader& out, const cs::Frame& frame) {
    out.set_seq(frame.seq);
    out.set_captured_us(frame.captured_us);
    out.set_input_seq(frame.input_seq);
    out.set_width(frame.width);
    out.set_height(frame.height);
    out.set_region_x(frame.region.x);
    out.set_region_y(frame.region.y);
    out.set_region_width(frame.region.width);
    out.set_region_height(frame.region.height);
    out.set_encoding(encoding_to_wire(frame.encoding));
    out.set_keyframe(frame.keyframe);
}

std::optional<cs::Frame> into_frame(const pb::FrameHeader& h, std::string_view data) {
    auto enc = encoding_from_wire(h.encoding());
    if (!enc) return std::nullopt;
    return cs::Frame{.seq = h.seq(),
                     .captured_us = h.captured_us(),
                     .input_seq = h.input_seq(),
                     .width = h.width(),
                     .height = h.height(),
                     .region = {.x = h.region_x(), .y = h.region_y(), .width = h.region_width(), .height = h.region_height()},
                     .encoding = *enc,
                     .keyframe = h.keyframe(),
                     .data = Bytes(data.begin(), data.end())};
}

// `+ 0.0f` turns -0.0 into 0.0: prost skips both as the default, protobuf-lite would write -0.0.
void input_msg(pb::InputMsg& out, const cs::InputEvent& event) {
    out.set_seq(event.seq);
    out.set_sent_us(event.sent_us);
    std::visit(
        [&](const auto& in) {
            using T = std::decay_t<decltype(in)>;
            if constexpr (std::is_same_v<T, cs::input::MouseMove>) {
                auto* m = out.mutable_mouse_move();
                m->set_x(in.x + 0.0f);
                m->set_y(in.y + 0.0f);
            } else if constexpr (std::is_same_v<T, cs::input::MouseButton>) {
                auto* m = out.mutable_mouse_button();
                m->set_x(in.x + 0.0f);
                m->set_y(in.y + 0.0f);
                m->set_button(static_cast<std::int32_t>(in.button) + 1);
                m->set_pressed(in.pressed);
                m->set_modifiers(modifiers_to_wire(in.modifiers));
            } else if constexpr (std::is_same_v<T, cs::input::Scroll>) {
                auto* m = out.mutable_scroll();
                m->set_x(in.x + 0.0f);
                m->set_y(in.y + 0.0f);
                m->set_dx(in.dx + 0.0f);
                m->set_dy(in.dy + 0.0f);
                m->set_modifiers(modifiers_to_wire(in.modifiers));
            } else if constexpr (std::is_same_v<T, cs::input::Key>) {
                auto* m = out.mutable_key();
                m->set_key(in.key);
                m->set_code(in.code);
                m->set_pressed(in.pressed);
                m->set_modifiers(modifiers_to_wire(in.modifiers));
            } else if constexpr (std::is_same_v<T, cs::input::Text>) {
                out.mutable_text()->set_text(in.text);
            } else {
                out.mutable_resize()->set_width(in.width);
                out.mutable_resize()->set_height(in.height);
            }
        },
        event.input);
}

std::optional<cs::InputEvent> into_event(const pb::InputMsg& msg) {
    std::optional<cs::Input> input;
    switch (msg.kind_case()) {
    case pb::InputMsg::kMouseMove: input = cs::input::MouseMove{.x = msg.mouse_move().x(), .y = msg.mouse_move().y()}; break;
    case pb::InputMsg::kMouseButton: {
        const auto& m = msg.mouse_button();
        if (m.button() < 1 || m.button() > WIRE_FORWARD) return std::nullopt;
        input = cs::input::MouseButton{.x = m.x(),
                                       .y = m.y(),
                                       .button = static_cast<cs::MouseButton>(m.button() - 1),
                                       .pressed = m.pressed(),
                                       .modifiers = modifiers_from_wire(m.modifiers())};
        break;
    }
    case pb::InputMsg::kScroll: {
        const auto& m = msg.scroll();
        input = cs::input::Scroll{.x = m.x(), .y = m.y(), .dx = m.dx(), .dy = m.dy(), .modifiers = modifiers_from_wire(m.modifiers())};
        break;
    }
    case pb::InputMsg::kKey: {
        const auto& m = msg.key();
        input = cs::input::Key{.key = m.key(), .code = m.code(), .pressed = m.pressed(), .modifiers = modifiers_from_wire(m.modifiers())};
        break;
    }
    case pb::InputMsg::kText: input = cs::input::Text{.text = msg.text().text()}; break;
    case pb::InputMsg::kResize: input = cs::input::Resize{.width = msg.resize().width(), .height = msg.resize().height()}; break;
    case pb::InputMsg::KIND_NOT_SET: return std::nullopt;
    }
    return cs::InputEvent{.seq = msg.seq(), .sent_us = msg.sent_us(), .input = std::move(*input)};
}

std::uint32_t crc32_of(std::span<const std::uint8_t> data) {
    uLong crc = ::crc32(0L, Z_NULL, 0);
    for (std::size_t off = 0; off < data.size();) {
        const auto n = static_cast<uInt>(std::min<std::size_t>(data.size() - off, 1U << 30U));
        crc = ::crc32(crc, data.data() + off, n);
        off += n;
    }
    return static_cast<std::uint32_t>(crc);
}

void encode_length_delimited(Bytes& out, const pb::StreamMessage& msg) {
    const auto size = msg.ByteSizeLong();
    loa::runtime::proto::put_varint(out, size);
    const auto at = out.size();
    out.resize(at + size);
    msg.SerializeWithCachedSizesToArray(out.data() + at);
}

} // namespace loa::surfaces::proto
