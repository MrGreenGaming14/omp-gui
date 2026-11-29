#pragma once

// Wire protocol between the host and the exec stub. The stub first writes `MAGIC` (so the host
// can find it in a serial console with boot messages); then both directions carry frames: a
// u32 LE body length and a postcard encoded `Request` or `Response`.

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/runtime/error.hpp"

namespace loa::sandbox {
class ByteReader;
class ByteWriter;
} // namespace loa::sandbox

namespace loa::sandbox::proto {

using Bytes = std::string;

inline constexpr std::uint32_t VERSION = 2;
inline constexpr std::string_view MAGIC{"\0LOA-STUB/2\n", 12};
inline constexpr std::uint32_t MAX_FRAME = 64u << 20;

struct ExecRequest {
    std::vector<std::string> argv;
    std::optional<std::string> cwd; // relative to the stub root
    std::vector<std::pair<std::string, std::string>> env;
    std::optional<Bytes> stdin_data;
    std::optional<std::uint64_t> timeout_ms; // kills the command's process group

    // `/bin/sh -c script sh args…`: the script sees `args` as `$1`, `$2`, ….
    [[nodiscard]] static ExecRequest shell(std::string_view script, const std::vector<std::string>& args = {});
    friend bool operator==(const ExecRequest&, const ExecRequest&) = default;
};

namespace request {
// Answered by `Stdout`/`Stderr` chunks, then `Exit` (or `Error`).
struct Exec {
    std::uint32_t id = 0;
    ExecRequest exec;
    friend bool operator==(const Exec&, const Exec&) = default;
};
struct Shutdown {
    friend bool operator==(const Shutdown&, const Shutdown&) = default;
};
} // namespace request
using Request = std::variant<request::Exec, request::Shutdown>;

struct ExitStatus {
    std::optional<std::int32_t> code;
    std::optional<std::int32_t> signal;
    bool timed_out = false;
    [[nodiscard]] bool success() const noexcept { return code == 0; }
    friend bool operator==(const ExitStatus&, const ExitStatus&) = default;
};

namespace response {
struct Ready {
    std::uint32_t version = 0;
    friend bool operator==(const Ready&, const Ready&) = default;
};
struct Stdout {
    std::uint32_t id = 0;
    Bytes data;
    friend bool operator==(const Stdout&, const Stdout&) = default;
};
struct Stderr {
    std::uint32_t id = 0;
    Bytes data;
    friend bool operator==(const Stderr&, const Stderr&) = default;
};
struct Exit {
    std::uint32_t id = 0;
    ExitStatus status;
    friend bool operator==(const Exit&, const Exit&) = default;
};
struct Error {
    std::uint32_t id = 0;
    std::string message;
    friend bool operator==(const Error&, const Error&) = default;
};
} // namespace response
using Response = std::variant<response::Ready, response::Stdout, response::Stderr, response::Exit, response::Error>;

// The request a response answers; none for `Ready`.
[[nodiscard]] std::optional<std::uint32_t> response_id(const Response& response) noexcept;
// Rust `{:?}` of a response, for error messages.
[[nodiscard]] std::string debug(const Response& response);

[[nodiscard]] Bytes encode(const Request& request);
[[nodiscard]] Bytes encode(const Response& response);
[[nodiscard]] Bytes frame(const Request& request);
[[nodiscard]] Bytes frame(const Response& response);
// Errors read "sandbox protocol: …" (`ErrorCode::parse`).
[[nodiscard]] std::expected<Request, loa::Error> decode_request(std::string_view body);
[[nodiscard]] std::expected<Response, loa::Error> decode_response(std::string_view body);

// Reads one frame body into `buf`; false on a clean end of stream before it.
[[nodiscard]] std::expected<bool, loa::Error> read_frame(ByteReader& reader, Bytes& buf);
// Consumes bytes through `MAGIC`; false if the stream ends first.
[[nodiscard]] std::expected<bool, loa::Error> skip_to_magic(ByteReader& reader);
// Writes `MAGIC` and the `Ready` frame.
[[nodiscard]] std::expected<void, loa::Error> write_hello(ByteWriter& writer);

} // namespace loa::sandbox::proto
