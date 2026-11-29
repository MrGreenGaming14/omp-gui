#pragma once

// Protobuf wire format of patches and DOMs (journal and peers); messages in
// libs/bus/proto/bus.proto. Encoding matches prost byte for byte.

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "loa/core/dom.hpp"
#include "loa/runtime/error.hpp"

namespace loa::bus::proto {

using Bytes = std::vector<std::uint8_t>;

namespace proto_error {
// Malformed protobuf (prost `DecodeError`).
struct Decode {
    std::string description;
    friend bool operator==(const Decode&, const Decode&) = default;
};
struct MissingOp {
    std::uint64_t seq = 0;
    friend bool operator==(const MissingOp&, const MissingOp&) = default;
};
struct MissingValue {
    friend bool operator==(const MissingValue&, const MissingValue&) = default;
};
struct UnknownKind {
    std::string kind;
    friend bool operator==(const UnknownKind&, const UnknownKind&) = default;
};
struct DuplicateAttr {
    std::string name;
    friend bool operator==(const DuplicateAttr&, const DuplicateAttr&) = default;
};
struct Parts {
    core::PartsError error;
    friend bool operator==(const Parts&, const Parts&) = default;
};
} // namespace proto_error

// Why wire data doesn't convert to `loa::core` types.
using ProtoError = std::variant<proto_error::Decode, proto_error::MissingOp, proto_error::MissingValue,
                                proto_error::UnknownKind, proto_error::DuplicateAttr, proto_error::Parts>;

[[nodiscard]] std::string to_string(const ProtoError& e);
[[nodiscard]] loa::Error to_error(const ProtoError& e);

// Appends the encoded message to `out`.
void encode(const core::Value& value, Bytes& out);
void encode(const core::Patch& patch, Bytes& out);

[[nodiscard]] Bytes encode_patch(const core::Patch& patch);
[[nodiscard]] Bytes encode_dom(const core::Dom& dom);

// Decodes one encoded `Patch` message.
[[nodiscard]] std::expected<core::Patch, ProtoError> decode_patch(std::span<const std::uint8_t> bytes);
// Decodes one encoded `Dom` message and checks that it forms a tree.
[[nodiscard]] std::expected<core::Dom, ProtoError> decode_dom(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::expected<core::Value, ProtoError> decode_value(std::span<const std::uint8_t> bytes);

} // namespace loa::bus::proto
