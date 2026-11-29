#include "loa/p2p/wire.hpp"

#include <concepts>
#include <format>
#include <tuple>
#include <utility>

#include "loa/bus/proto.hpp"
#include "loa/core/patch.hpp"
#include "loa/runtime/proto.hpp"

namespace loa::p2p::wire {
namespace {

namespace pb = loa::runtime::proto;
using pb::WireType;
using Span = std::span<const std::uint8_t>;

// One message field: its number and member.
template <class M, class T>
struct F {
    std::uint32_t n;
    T M::*member;
};
template <class M, class T>
F(std::uint32_t, T M::*) -> F<M, T>;

#define SCHEMA(M, ...) \
    [[maybe_unused]] constexpr auto schema(std::type_identity<M>) { return std::tuple{__VA_ARGS__}; }
SCHEMA(Ack, F{1, &Ack::error})
SCHEMA(ProtocolVersion, F{1, &ProtocolVersion::name}, F{2, &ProtocolVersion::version})
SCHEMA(Hello, F{1, &Hello::app_version}, F{2, &Hello::protocols}, F{3, &Hello::name})
SCHEMA(Presence, F{1, &Presence::online}, F{2, &Presence::last_seen_ms})
SCHEMA(GrantDelivery, F{1, &GrantDelivery::token}, F{2, &GrantDelivery::root})
SCHEMA(GrantRenewal, F{1, &GrantRenewal::grant_id})
SCHEMA(GrantRenewalResult, F{1, &GrantRenewalResult::token}, F{2, &GrantRenewalResult::refusal})
SCHEMA(GrantRevocation, F{1, &GrantRevocation::grant_id})
SCHEMA(Challenge, F{1, &Challenge::nonce})
SCHEMA(PresentedGrant, F{1, &PresentedGrant::token}, F{2, &PresentedGrant::proof})
SCHEMA(Present, F{1, &Present::grants})
SCHEMA(ListSessions)
SCHEMA(SessionEntry, F{1, &SessionEntry::id}, F{2, &SessionEntry::title}, F{3, &SessionEntry::harness},
       F{4, &SessionEntry::created_ms}, F{5, &SessionEntry::actions}, F{6, &SessionEntry::partial},
       F{7, &SessionEntry::last_seq})
SCHEMA(SessionList, F{1, &SessionList::sessions})
SCHEMA(Seed, F{1, &Seed::source_seq}, F{2, &Seed::patches}, F{3, &Seed::actions})
SCHEMA(DriveResult, F{1, &DriveResult::patch}, F{2, &DriveResult::conflict_current}, F{3, &DriveResult::error})
SCHEMA(Prompt, F{1, &Prompt::session}, F{2, &Prompt::text})
SCHEMA(Answer, F{1, &Answer::session}, F{2, &Answer::decision}, F{3, &Answer::values}, F{4, &Answer::reason})
SCHEMA(Subscribe, F{1, &Subscribe::session}, F{2, &Subscribe::after_source_seq})
SCHEMA(WireUpdate, F{1, &WireUpdate::source_seq}, F{2, &WireUpdate::patch})
SCHEMA(Drive, F{1, &Drive::session}, F{2, &Drive::base_seq}, F{3, &Drive::draft}, F{4, &Drive::ts})
SCHEMA(FolderRequest, F{1, &FolderRequest::op}, F{2, &FolderRequest::folder}, F{3, &FolderRequest::path},
       F{4, &FolderRequest::size}, F{5, &FolderRequest::data})
SCHEMA(WireEntry, F{1, &WireEntry::name}, F{2, &WireEntry::dir}, F{3, &WireEntry::size})
SCHEMA(FolderReply, F{1, &FolderReply::error}, F{2, &FolderReply::ready}, F{3, &FolderReply::entries},
       F{4, &FolderReply::data}, F{5, &FolderReply::done})
#undef SCHEMA

// A set value, or one element of a repeated field: always written.
template <class T>
void put_set(Bytes& out, std::uint32_t field, const T& v) {
    if constexpr (std::integral<T>) {
        pb::put_tag(out, field, WireType::varint);
        pb::put_varint(out, static_cast<std::uint64_t>(v));
    } else if constexpr (std::is_same_v<T, std::string>) {
        pb::put_tag(out, field, WireType::len);
        pb::put_len(out, std::string_view(v));
    } else if constexpr (std::is_same_v<T, Bytes>) {
        pb::put_tag(out, field, WireType::len);
        pb::put_len(out, Span(v));
    } else {
        Bytes inner;
        encode(v, inner);
        put_set(out, field, inner);
    }
}

// A plain proto3 scalar is omitted at its default.
void put(Bytes& out, std::uint32_t field, const std::string& s) {
    if (!s.empty()) put_set(out, field, s);
}
void put(Bytes& out, std::uint32_t field, const Bytes& b) {
    if (!b.empty()) put_set(out, field, b);
}
template <std::integral T>
void put(Bytes& out, std::uint32_t field, T v) {
    if (v != 0) put_set(out, field, v);
}
template <class T>
void put(Bytes& out, std::uint32_t field, const std::optional<T>& v) {
    if (v) put_set(out, field, *v);
}
template <class T>
void put(Bytes& out, std::uint32_t field, const std::vector<T>& v) {
    for (const auto& item : v) put_set(out, field, item);
}

template <class T>
T pull(std::expected<T, loa::Error> v) {
    if (!v) raise(NodeError::Kind::decode, v.error().message());
    return std::move(*v);
}

Span read_len(pb::Tag tag, pb::Reader& r) {
    if (tag.type != WireType::len) raise(NodeError::Kind::decode, std::format("invalid wire type for field {}", tag.field));
    return pull(r.len());
}
void read(pb::Tag tag, pb::Reader& r, std::string& out) {
    const auto s = read_len(tag, r);
    out.assign(s.begin(), s.end());
}
void read(pb::Tag tag, pb::Reader& r, Bytes& out) {
    const auto s = read_len(tag, r);
    out.assign(s.begin(), s.end());
}
template <std::integral T>
void read(pb::Tag tag, pb::Reader& r, T& out) {
    if (tag.type != WireType::varint) raise(NodeError::Kind::decode, std::format("invalid wire type for field {}", tag.field));
    out = static_cast<T>(pull(r.varint()));
}
template <class M>
void read(pb::Tag tag, pb::Reader& r, M& out) {
    must(decode(read_len(tag, r), out));
}
template <class T>
void read(pb::Tag tag, pb::Reader& r, std::optional<T>& out) {
    read(tag, r, out.emplace());
}
template <class T>
void read(pb::Tag tag, pb::Reader& r, std::vector<T>& out) {
    read(tag, r, out.emplace_back());
}

// Calls `on(tag, reader)` per field; unknown fields (`on` returns false) are skipped.
template <class On>
Result<> fields(Span bytes, On&& on) {
    return guard([&] {
        pb::Reader r(bytes);
        while (!r.done()) {
            const auto tag = pull(r.tag());
            if (!on(tag, r))
                if (auto skipped = r.skip(tag); !skipped) raise(NodeError::Kind::decode, skipped.error().message());
        }
    });
}

template <class M>
void encode_fields(const M& m, Bytes& out) {
    std::apply([&](auto... f) { (put(out, f.n, m.*f.member), ...); }, schema(std::type_identity<M>{}));
}

template <class M>
Result<> decode_fields(Span bytes, M& m) {
    m = M{};
    return fields(bytes, [&](pb::Tag tag, pb::Reader& r) {
        bool known = false;
        std::apply([&](auto... f) { ((tag.field == f.n ? (read(tag, r, m.*f.member), known = true) : false), ...); },
                   schema(std::type_identity<M>{}));
        return known;
    });
}

// A oneof alternative; a repeated one merges into the earlier value, as prost does.
template <class Variant, std::size_t I = 0>
bool oneof(pb::Tag tag, pb::Reader& r, std::optional<Variant>& body) {
    if constexpr (I == std::variant_size_v<Variant>) {
        return false;
    } else {
        if (tag.field != I + 1) return oneof<Variant, I + 1>(tag, r, body);
        const auto s = read_len(tag, r);
        std::variant_alternative_t<I, Variant> value;
        Bytes merged;
        if (body && body->index() == I) encode(std::get<I>(*body), merged);
        merged.insert(merged.end(), s.begin(), s.end());
        must(decode(merged, value));
        body.emplace(std::in_place_index<I>, std::move(value));
        return true;
    }
}

template <class M>
void encode_oneof(const M& m, Bytes& out) {
    if (m.body) std::visit([&](const auto& v) { put_set(out, static_cast<std::uint32_t>(m.body->index() + 1), v); }, *m.body);
}

template <class M>
Result<> decode_oneof(Span bytes, M& m) {
    m = {};
    return fields(bytes, [&](pb::Tag tag, pb::Reader& r) { return oneof(tag, r, m.body); });
}

template <class M>
Result<M> frame_ack(M message) {
    if (!message.body) return fail(NodeError::Kind::protocol, "empty frame");
    if (const auto* a = std::get_if<Ack>(&*message.body); a && !a->error.empty())
        return fail(NodeError::Kind::refused, a->error);
    return message;
}

} // namespace

#define CODEC(M)                                                                \
    void encode(const M& m, Bytes& out) { encode_fields(m, out); }              \
    Result<> decode(Span bytes, M& m) { return decode_fields(bytes, m); }
CODEC(Ack)
CODEC(ProtocolVersion)
CODEC(Hello)
CODEC(Presence)
CODEC(GrantDelivery)
CODEC(GrantRenewal)
CODEC(GrantRenewalResult)
CODEC(GrantRevocation)
CODEC(Challenge)
CODEC(PresentedGrant)
CODEC(Present)
CODEC(ListSessions)
CODEC(SessionEntry)
CODEC(SessionList)
CODEC(Seed)
CODEC(DriveResult)
CODEC(Prompt)
CODEC(Answer)
CODEC(Subscribe)
CODEC(WireUpdate)
CODEC(Drive)
CODEC(FolderRequest)
CODEC(WireEntry)
CODEC(FolderReply)
#undef CODEC

void encode(const ControlFrame& m, Bytes& out) { encode_oneof(m, out); }
void encode(const Frame& m, Bytes& out) { encode_oneof(m, out); }
Result<> decode(Span bytes, ControlFrame& m) { return decode_oneof(bytes, m); }
Result<> decode(Span bytes, Frame& m) { return decode_oneof(bytes, m); }

Result<> send_frame(SendHalf& tx, Span body) {
    if (body.empty() || body.size() > MAX_FRAME_SIZE)
        return fail(NodeError::Kind::protocol,
                    std::format("frame of {} bytes is empty or exceeds {}", body.size(), MAX_FRAME_SIZE));
    const auto len = static_cast<std::uint32_t>(body.size());
    Bytes framed{static_cast<std::uint8_t>(len >> 24), static_cast<std::uint8_t>(len >> 16),
                 static_cast<std::uint8_t>(len >> 8), static_cast<std::uint8_t>(len)};
    framed.insert(framed.end(), body.begin(), body.end());
    return tx.write_all(framed);
}

Result<std::optional<Bytes>> recv_frame(RecvHalf& rx) {
    std::uint8_t header[4];
    auto first = rx.read(std::span(header, 1));
    if (!first) return std::unexpected(first.error());
    if (*first == 0) return std::optional<Bytes>();
    if (auto rest = rx.read_exact(std::span(header + 1, 3)); !rest) return std::unexpected(rest.error());
    const std::size_t len = (std::size_t{header[0]} << 24) | (std::size_t{header[1]} << 16) |
                            (std::size_t{header[2]} << 8) | std::size_t{header[3]};
    if (len == 0 || len > MAX_FRAME_SIZE) return fail(NodeError::Kind::protocol, std::format("invalid frame size: {}", len));
    Bytes data(len);
    if (auto body = rx.read_exact(data); !body) return std::unexpected(body.error());
    return std::optional<Bytes>(std::move(data));
}

ControlFrame make_ack(std::type_identity<ControlFrame>, std::optional<std::string> error) {
    return ControlFrame{Control(std::in_place_type<Ack>, Ack{error.value_or("")})};
}
Frame make_ack(std::type_identity<Frame>, std::optional<std::string> error) {
    return Frame{Body(std::in_place_type<Ack>, Ack{error.value_or("")})};
}
FolderReply make_ack(std::type_identity<FolderReply>, std::optional<std::string> error) {
    return FolderReply{.error = error.value_or(""), .ready = !error, .done = error.has_value()};
}

Result<ControlFrame> into_ack(ControlFrame message) { return frame_ack(std::move(message)); }
Result<Frame> into_ack(Frame message) { return frame_ack(std::move(message)); }
Result<FolderReply> into_ack(FolderReply message) {
    if (!message.error.empty()) return fail(NodeError::Kind::refused, message.error);
    return message;
}

WirePatch to_wire(const loa::core::Patch& patch) { return loa::bus::proto::encode_patch(patch); }

Result<std::vector<loa::core::Patch>> patches(std::span<const WirePatch> wire) {
    std::vector<loa::core::Patch> out;
    for (const auto& bytes : wire) {
        auto patch = loa::bus::proto::decode_patch(bytes);
        if (!patch) return fail(NodeError::Kind::protocol, loa::bus::proto::to_string(patch.error()));
        out.push_back(std::move(*patch));
    }
    return out;
}

} // namespace loa::p2p::wire
