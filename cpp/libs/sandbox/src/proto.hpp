#pragma once

// Internal: the host/stub wire. The stub first writes `MAGIC` (so the host can find it in a
// serial console after boot messages); then both directions carry frames: a u32 LE body length
// and a body of one tag byte, a u32 id and the fields of that tag (u32/u64 LE, strings with a
// u32 length, options with a 0/1 byte).

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "loa/sandbox/sandbox.hpp"

namespace loa::sandbox::wire {

inline constexpr std::uint32_t VERSION = 3;
inline constexpr std::string_view MAGIC{"\0LOA-STUB/3\n", 12};
inline constexpr std::uint32_t MAX_FRAME = 64u << 20;

enum class Tag : std::uint8_t { exec, shutdown, ready, out, err, exit, error };

// One message of either direction; `id` is the protocol version for `ready`, `data` the bytes
// of `out`/`err` and the text of `error`.
struct Msg {
    Tag tag = Tag::shutdown;
    std::uint32_t id = 0;
    ExecRequest exec;
    std::string data;
    ExitStatus status;
};

[[nodiscard]] std::string frame(const Msg& msg);
[[nodiscard]] Result<Msg> decode(std::string_view body);
// Reads one frame body into `buf`; false on a clean end of stream before it.
[[nodiscard]] Result<bool> read_frame(const Channel& in, std::string& buf);
// Consumes bytes through `MAGIC`; false if the stream ends first.
[[nodiscard]] Result<bool> skip_to_magic(const Channel& in);
// `MAGIC` and the `ready` frame.
[[nodiscard]] std::string hello();

// The stdin/stdout of `process` as a channel.
[[nodiscard]] Channel process_channel(std::shared_ptr<runtime::Process> process);
// Invalid UTF-8 replaced by U+FFFD, optionally trimmed.
[[nodiscard]] std::string lossy(std::string_view s, bool trim = false);

} // namespace loa::sandbox::wire
