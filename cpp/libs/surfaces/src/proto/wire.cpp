#include "loa/surfaces/proto/wire.hpp"

#include <bit>
#include <format>
#include <tuple>

#include "loa/runtime/proto.hpp"

namespace loa::surfaces::proto {

namespace pb = loa::runtime::proto;
namespace cs = loa::contracts::surface;
using pb::WireType;

namespace {

// Field tables: (field number, member). A `std::optional<std::variant<...>>`
// member is a oneof whose alternatives take consecutive tags from its number.
template <typename M, typename T>
struct Field {
    std::uint32_t num;
    T M::*ptr;
};

template <typename M>
auto schema();

#define LOA_SCHEMA(M, ...)            \
    template <>                       \
    auto schema<M>() {                \
        [[maybe_unused]] typedef M S; \
        return std::tuple{__VA_ARGS__}; \
    }
#define LOA_F(n, f) Field{n, &S::f}

LOA_SCHEMA(Open, LOA_F(1, version), LOA_F(2, uri), LOA_F(3, encodings))
LOA_SCHEMA(SurfaceInfoMsg, LOA_F(1, uri), LOA_F(2, name), LOA_F(3, width), LOA_F(4, height), LOA_F(5, mode), LOA_F(6, mime))
LOA_SCHEMA(StreamInfoMsg, LOA_F(1, encoding), LOA_F(2, encoder), LOA_F(3, hardware))
LOA_SCHEMA(Accept, LOA_F(1, version), LOA_F(2, info), LOA_F(3, datagrams), LOA_F(4, stream))
LOA_SCHEMA(Reject, LOA_F(1, code), LOA_F(2, reason))
LOA_SCHEMA(KeyframeRequest)
LOA_SCHEMA(Resize, LOA_F(1, width), LOA_F(2, height))
LOA_SCHEMA(Close, LOA_F(1, reason))
LOA_SCHEMA(MouseMoveMsg, LOA_F(1, x), LOA_F(2, y))
LOA_SCHEMA(MouseButtonMsg, LOA_F(1, x), LOA_F(2, y), LOA_F(3, button), LOA_F(4, pressed), LOA_F(5, modifiers))
LOA_SCHEMA(ScrollMsg, LOA_F(1, x), LOA_F(2, y), LOA_F(3, dx), LOA_F(4, dy), LOA_F(5, modifiers))
LOA_SCHEMA(KeyMsg, LOA_F(1, key), LOA_F(2, code), LOA_F(3, pressed), LOA_F(4, modifiers))
LOA_SCHEMA(TextMsg, LOA_F(1, text))
LOA_SCHEMA(InputMsg, LOA_F(1, seq), LOA_F(2, sent_us), LOA_F(3, kind))
LOA_SCHEMA(FrameHeader, LOA_F(1, seq), LOA_F(2, captured_us), LOA_F(3, input_seq), LOA_F(4, width), LOA_F(5, height),
           LOA_F(6, region_x), LOA_F(7, region_y), LOA_F(8, region_width), LOA_F(9, region_height), LOA_F(10, encoding),
           LOA_F(11, keyframe))
LOA_SCHEMA(FrameMsg, LOA_F(1, header), LOA_F(2, data))
LOA_SCHEMA(Fragment, LOA_F(1, seq), LOA_F(2, index), LOA_F(3, count), LOA_F(4, header), LOA_F(5, data))
LOA_SCHEMA(DocumentHeader, LOA_F(1, name), LOA_F(2, mime), LOA_F(3, length), LOA_F(4, crc32))
LOA_SCHEMA(DocumentChunk, LOA_F(1, offset), LOA_F(2, data))
LOA_SCHEMA(StreamMessage, LOA_F(1, body))
LOA_SCHEMA(Datagram, LOA_F(1, kind))

#undef LOA_F
#undef LOA_SCHEMA

template <typename T>
struct Oneof : std::false_type {};
template <typename... A>
struct Oneof<std::optional<std::variant<A...>>> : std::true_type {};
template <typename T>
struct Opt : std::false_type {};
template <typename T>
struct Opt<std::optional<T>> : std::true_type {};

// ---- encoding (prost proto3 rules: scalars at their default are omitted) ----

template <typename M>
void enc(Bytes& out, const M& m);

// A nested message: always written when present, even if empty.
template <typename M>
void put_msg(Bytes& out, std::uint32_t field, const M& msg) {
    pb::put_msg(out, field, [&](Bytes& inner) { enc(inner, msg); });
}

template <typename T>
void enc_field(Bytes& out, std::uint32_t n, const T& v) {
    if constexpr (std::is_same_v<T, std::uint32_t> || std::is_same_v<T, std::uint64_t>) {
        pb::put_u64(out, n, v);
    } else if constexpr (std::is_same_v<T, std::int32_t>) {
        pb::put_i32(out, n, v);
    } else if constexpr (std::is_same_v<T, bool>) {
        pb::put_bool(out, n, v);
    } else if constexpr (std::is_same_v<T, float>) {
        pb::put_float(out, n, v);
    } else if constexpr (std::is_same_v<T, std::string>) {
        pb::put_str(out, n, v);
    } else if constexpr (std::is_same_v<T, Bytes>) {
        pb::put_bytes(out, n, v);
    } else if constexpr (std::is_same_v<T, std::optional<std::string>>) {
        if (v) pb::put_str(out, n, *v, true);
    } else if constexpr (std::is_same_v<T, std::vector<std::int32_t>>) {
        if (v.empty()) return;
        Bytes packed;
        for (auto e : v) pb::put_varint(packed, static_cast<std::uint64_t>(static_cast<std::int64_t>(e)));
        pb::put_tag(out, n, WireType::len);
        pb::put_len(out, std::span<const std::uint8_t>(packed));
    } else if constexpr (Oneof<T>::value) {
        if (v) std::visit([&](const auto& k) { put_msg(out, n + static_cast<std::uint32_t>(v->index()), k); }, *v);
    } else {
        static_assert(Opt<T>::value);
        if (v) put_msg(out, n, *v);
    }
}

template <typename M>
void enc(Bytes& out, const M& m) {
    std::apply([&](const auto&... f) { (enc_field(out, f.num, m.*f.ptr), ...); }, schema<M>());
}

// ---- decoding ----

template <typename T>
using Ex = std::expected<T, loa::Error>;

loa::Error wire_error(std::uint32_t field, WireType got) {
    return loa::Error(ErrorCode::parse,
                      std::format("proto: field {} has unexpected wire type {}", field, static_cast<int>(got)));
}

Ex<std::uint64_t> want_varint(pb::Reader& r, pb::Tag t) {
    if (t.type != WireType::varint) return std::unexpected(wire_error(t.field, t.type));
    return r.varint();
}

Ex<std::span<const std::uint8_t>> want_len(pb::Reader& r, pb::Tag t) {
    if (t.type != WireType::len) return std::unexpected(wire_error(t.field, t.type));
    return r.len();
}

template <typename M>
Ex<M> dec(std::span<const std::uint8_t> bytes);

template <typename M>
Ex<M> want_msg(pb::Reader& r, pb::Tag t) {
    return want_len(r, t).and_then([](auto bytes) { return dec<M>(bytes); });
}

template <typename T>
Ex<T> want(pb::Reader& r, pb::Tag t) {
    if constexpr (std::is_same_v<T, std::uint64_t>) {
        return want_varint(r, t);
    } else if constexpr (std::is_same_v<T, std::uint32_t>) {
        return want_varint(r, t).transform([](auto v) { return static_cast<std::uint32_t>(v); });
    } else if constexpr (std::is_same_v<T, std::int32_t>) {
        return want_varint(r, t).transform([](auto v) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(v)); });
    } else if constexpr (std::is_same_v<T, bool>) {
        return want_varint(r, t).transform([](auto v) { return v != 0; });
    } else if constexpr (std::is_same_v<T, float>) {
        if (t.type != WireType::fixed32) return std::unexpected(wire_error(t.field, t.type));
        return r.fixed32().transform([](auto v) { return std::bit_cast<float>(v); });
    } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, Bytes>) {
        return want_len(r, t).transform([](auto v) { return T(v.begin(), v.end()); });
    } else {
        return want_msg<T>(r, t);
    }
}

template <typename T, typename V>
Ex<bool> set(T& lhs, Ex<V> v) {
    if (!v) return std::unexpected(std::move(v).error());
    lhs = std::move(*v);
    return true;
}

template <typename V, std::size_t... I>
Ex<bool> dec_oneof(pb::Reader& r, pb::Tag t, std::size_t idx, std::optional<V>& v, std::index_sequence<I...>) {
    Ex<bool> res = false;
    (void)((idx == I && (res = set(v, want_msg<std::variant_alternative_t<I, V>>(r, t)), true)) || ...);
    return res;
}

// Decodes tag `t` into `v` if it is field `n`; false when it is not.
template <typename T>
Ex<bool> dec_field(pb::Reader& r, pb::Tag t, std::uint32_t n, T& v) {
    if constexpr (Oneof<T>::value) {
        using V = typename T::value_type;
        if (t.field < n || t.field - n >= std::variant_size_v<V>) return false;
        return dec_oneof(r, t, t.field - n, v, std::make_index_sequence<std::variant_size_v<V>>{});
    } else {
        if (t.field != n) return false;
        if constexpr (std::is_same_v<T, std::vector<std::int32_t>>) {
            if (t.type != WireType::len) {
                return want<std::int32_t>(r, t).transform([&](auto e) { return v.push_back(e), true; });
            }
            auto packed = r.len();
            if (!packed) return std::unexpected(packed.error());
            pb::Reader p(*packed);
            while (!p.done()) {
                auto e = p.varint();
                if (!e) return std::unexpected(e.error());
                v.push_back(static_cast<std::int32_t>(static_cast<std::uint32_t>(*e)));
            }
            return true;
        } else if constexpr (Opt<T>::value) {
            return set(v, want<typename T::value_type>(r, t));
        } else {
            return set(v, want<T>(r, t));
        }
    }
}

// Unknown fields are skipped.
template <typename M>
Ex<M> dec(std::span<const std::uint8_t> bytes) {
    M m{};
    pb::Reader r(bytes);
    while (!r.done()) {
        auto t = r.tag();
        if (!t) return std::unexpected(t.error());
        Ex<bool> known = false;
        std::apply([&](const auto&... f) { (void)(((known = dec_field(r, *t, f.num, m.*f.ptr)), !known || *known) || ...); },
                   schema<M>());
        if (!known) return std::unexpected(known.error());
        if (!*known) {
            if (auto s = r.skip(*t); !s) return std::unexpected(s.error());
        }
    }
    return m;
}

template <typename M>
Bytes to_vec(const M& msg) {
    Bytes out;
    enc(out, msg);
    return out;
}

} // namespace

void encode(Bytes& out, const StreamMessage& msg) { enc(out, msg); }
void encode(Bytes& out, const Datagram& msg) { enc(out, msg); }
void encode(Bytes& out, const InputMsg& msg) { enc(out, msg); }

void encode_length_delimited(Bytes& out, const StreamMessage& msg) {
    pb::put_len(out, std::span<const std::uint8_t>(to_vec(msg)));
}

Bytes encode_to_vec(const StreamMessage& msg) { return to_vec(msg); }
Bytes encode_to_vec(const Datagram& msg) { return to_vec(msg); }
Bytes encode_to_vec(const InputMsg& msg) { return to_vec(msg); }

std::expected<StreamMessage, loa::Error> decode_stream_message(std::span<const std::uint8_t> bytes) {
    return dec<StreamMessage>(bytes);
}

std::expected<Datagram, loa::Error> decode_datagram(std::span<const std::uint8_t> bytes) {
    return dec<Datagram>(bytes);
}

std::expected<InputMsg, loa::Error> decode_input_msg(std::span<const std::uint8_t> bytes) {
    return dec<InputMsg>(bytes);
}

// Wire enums number the contract enumerators from 1; 0 is `Unspecified`.
std::int32_t encoding_to_wire(cs::Encoding value) noexcept { return static_cast<std::int32_t>(value) + 1; }

std::optional<cs::Encoding> encoding_from_wire(std::int32_t value) noexcept {
    if (value < 1 || value > static_cast<std::int32_t>(WireEncoding::Hevc)) return std::nullopt;
    return static_cast<cs::Encoding>(value - 1);
}

std::int32_t button_to_wire(cs::MouseButton value) noexcept { return static_cast<std::int32_t>(value) + 1; }

std::optional<cs::MouseButton> button_from_wire(std::int32_t value) noexcept {
    if (value < 1 || value > static_cast<std::int32_t>(WireButton::Forward)) return std::nullopt;
    return static_cast<cs::MouseButton>(value - 1);
}

std::int32_t mode_to_wire(cs::SurfaceMode value) noexcept {
    return static_cast<std::int32_t>(value == cs::SurfaceMode::Pixel ? WireMode::Pixel : WireMode::Document);
}

std::optional<cs::SurfaceMode> mode_from_wire(std::int32_t value) noexcept {
    switch (static_cast<WireMode>(value)) {
    case WireMode::Pixel: return cs::SurfaceMode::Pixel;
    case WireMode::Document: return cs::SurfaceMode::Document;
    default: return std::nullopt;
    }
}

bool is_video(cs::Encoding encoding) noexcept {
    return encoding == cs::Encoding::H264 || encoding == cs::Encoding::Hevc;
}

StreamInfoMsg stream_info_to_wire(const cs::StreamInfo& stream) {
    return {.encoding = encoding_to_wire(stream.encoding), .encoder = stream.encoder, .hardware = stream.hardware};
}

std::optional<cs::StreamInfo> stream_info_from_wire(const StreamInfoMsg& msg) {
    auto encoding = encoding_from_wire(msg.encoding);
    if (!encoding) return std::nullopt;
    return cs::StreamInfo{.encoding = *encoding, .encoder = msg.encoder, .hardware = msg.hardware};
}

SurfaceInfoMsg surface_info_to_wire(const cs::SurfaceInfo& info) {
    return {.uri = info.uri.as_str(),
            .name = info.name,
            .width = info.width,
            .height = info.height,
            .mode = mode_to_wire(info.mode),
            .mime = info.mime};
}

Result<cs::SurfaceInfo> surface_info_from_wire(const SurfaceInfoMsg& msg) {
    auto mode = mode_from_wire(msg.mode);
    if (!mode) return std::unexpected(ProtoError::protocol(std::format("unknown surface mode {}", msg.mode)));
    auto uri = cs::SurfaceUri::parse(msg.uri);
    if (!uri) return std::unexpected(ProtoError(uri.error()));
    return cs::SurfaceInfo{.uri = std::move(*uri),
                           .name = msg.name,
                           .width = msg.width,
                           .height = msg.height,
                           .mode = *mode,
                           .mime = msg.mime};
}

FrameHeader FrameHeader::from(const cs::Frame& frame) {
    return {.seq = frame.seq,
            .captured_us = frame.captured_us,
            .input_seq = frame.input_seq,
            .width = frame.width,
            .height = frame.height,
            .region_x = frame.region.x,
            .region_y = frame.region.y,
            .region_width = frame.region.width,
            .region_height = frame.region.height,
            .encoding = encoding_to_wire(frame.encoding),
            .keyframe = frame.keyframe};
}

std::optional<cs::Frame> FrameHeader::into_frame(Bytes data) const {
    auto enc = encoding_from_wire(encoding);
    if (!enc) return std::nullopt;
    return cs::Frame{.seq = seq,
                     .captured_us = captured_us,
                     .input_seq = input_seq,
                     .width = width,
                     .height = height,
                     .region = {.x = region_x, .y = region_y, .width = region_width, .height = region_height},
                     .encoding = *enc,
                     .keyframe = keyframe,
                     .data = std::move(data)};
}

std::uint32_t modifiers_to_wire(cs::Modifiers m) noexcept {
    return static_cast<std::uint32_t>(m.shift) | static_cast<std::uint32_t>(m.ctrl) << 1U |
           static_cast<std::uint32_t>(m.alt) << 2U | static_cast<std::uint32_t>(m.meta) << 3U;
}

cs::Modifiers modifiers_from_wire(std::uint32_t bits) noexcept {
    auto on = [bits](unsigned bit) { return (bits & (1U << bit)) != 0; };
    return {.shift = on(0), .ctrl = on(1), .alt = on(2), .meta = on(3)};
}

InputMsg InputMsg::from(const cs::InputEvent& event) {
    InputKind kind = std::visit(
        [](const auto& in) -> InputKind {
            using T = std::decay_t<decltype(in)>;
            if constexpr (std::is_same_v<T, cs::input::MouseMove>) {
                return MouseMoveMsg{.x = in.x, .y = in.y};
            } else if constexpr (std::is_same_v<T, cs::input::MouseButton>) {
                return MouseButtonMsg{.x = in.x,
                                      .y = in.y,
                                      .button = button_to_wire(in.button),
                                      .pressed = in.pressed,
                                      .modifiers = modifiers_to_wire(in.modifiers)};
            } else if constexpr (std::is_same_v<T, cs::input::Scroll>) {
                return ScrollMsg{.x = in.x, .y = in.y, .dx = in.dx, .dy = in.dy, .modifiers = modifiers_to_wire(in.modifiers)};
            } else if constexpr (std::is_same_v<T, cs::input::Key>) {
                return KeyMsg{.key = in.key, .code = in.code, .pressed = in.pressed, .modifiers = modifiers_to_wire(in.modifiers)};
            } else if constexpr (std::is_same_v<T, cs::input::Text>) {
                return TextMsg{.text = in.text};
            } else {
                return Resize{.width = in.width, .height = in.height};
            }
        },
        event.input);
    return {.seq = event.seq, .sent_us = event.sent_us, .kind = std::move(kind)};
}

std::optional<cs::InputEvent> InputMsg::into_event() const& {
    if (!kind) return std::nullopt;
    std::optional<cs::Input> input = std::visit(
        [](const auto& m) -> std::optional<cs::Input> {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, MouseMoveMsg>) {
                return cs::input::MouseMove{.x = m.x, .y = m.y};
            } else if constexpr (std::is_same_v<T, MouseButtonMsg>) {
                auto button = button_from_wire(m.button);
                if (!button) return std::nullopt;
                return cs::input::MouseButton{
                    .x = m.x, .y = m.y, .button = *button, .pressed = m.pressed, .modifiers = modifiers_from_wire(m.modifiers)};
            } else if constexpr (std::is_same_v<T, ScrollMsg>) {
                return cs::input::Scroll{.x = m.x, .y = m.y, .dx = m.dx, .dy = m.dy, .modifiers = modifiers_from_wire(m.modifiers)};
            } else if constexpr (std::is_same_v<T, KeyMsg>) {
                return cs::input::Key{.key = m.key, .code = m.code, .pressed = m.pressed, .modifiers = modifiers_from_wire(m.modifiers)};
            } else if constexpr (std::is_same_v<T, TextMsg>) {
                return cs::input::Text{.text = m.text};
            } else {
                return cs::input::Resize{.width = m.width, .height = m.height};
            }
        },
        *kind);
    if (!input) return std::nullopt;
    return cs::InputEvent{.seq = seq, .sent_us = sent_us, .input = std::move(*input)};
}

} // namespace loa::surfaces::proto
