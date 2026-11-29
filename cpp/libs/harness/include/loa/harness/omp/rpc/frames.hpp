#pragma once

// `OmpFrames`: omp's envelope on `kit::StdioRpc`. Commands carry their `type` and a string
// `id`; responses name the command; host callbacks are requests; oversized frames arrive as
// `rpc_chunk` sequences (protocol v2) and are reassembled here.

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>

#include "loa/harness/omp/rpc/command.hpp"

namespace loa::harness::omp::rpc {

// Reassembly limit used until omp advertises its own.
inline constexpr std::uint64_t DEFAULT_REASSEMBLY_LIMIT = 64ull * 1024 * 1024;

// One piece of an oversized frame; `data` is padded standard base64.
struct Chunk {
    std::string chunk_id;
    std::uint32_t index = 0;
    std::uint32_t count = 0;
    std::uint64_t byte_length = 0;
    std::string data;

    [[nodiscard]] Json to_json() const;
    friend bool operator==(const Chunk&, const Chunk&) = default;
};

template <> RpcResult<Chunk> decode_as<Chunk>(const Json& data);

struct ChunkError {
    enum Kind { OutOfOrder, Interrupted, TooLarge, Length, Base64 } kind;
    std::string message;
    friend bool operator==(const ChunkError&, const ChunkError&) = default;
};

// Decodes standard base64 with canonical padding, appending to `out`; false on bad input.
[[nodiscard]] bool base64_decode(std::string_view text, std::string& out);

// Collects one chunk sequence at a time, enforcing `rpc.md`: no interleaving, no gaps, a
// declared length, and a size cap (`maxReassembledFrameBytes`).
class Reassembler {
  public:
    explicit Reassembler(std::uint64_t max_bytes) : max_bytes_(max_bytes) {}

    // Drops an open sequence because a non-chunk frame interrupted it.
    std::optional<ChunkError> interrupt();
    // The whole frame once its last chunk arrived. Any error drops the open sequence.
    std::expected<std::optional<std::string>, ChunkError> push(const Chunk& chunk);

  private:
    struct Partial {
        std::string chunk_id;
        std::uint32_t count = 0;
        std::uint32_t next = 0;
        std::uint64_t byte_length = 0;
        std::string bytes;
    };
    std::uint64_t max_bytes_;
    std::optional<Partial> partial_;
};

// The omp `Framing`. Copies share one reassembler. Host callbacks answer with their whole
// result frame; an error becomes an error result of the callback's kind.
class OmpFrames final : public loa::harness::kit::Framing {
  public:
    OmpFrames();
    [[nodiscard]] Json request(const Json& id, std::string_view method, Json params) const override;
    [[nodiscard]] Json notification(std::string_view method, Json params) const override;
    [[nodiscard]] Json response(Json id, std::string_view method, RpcResult<Json> result) const override;
    [[nodiscard]] std::optional<loa::harness::kit::Incoming> classify(Json msg) const override;

  private:
    struct State;
    [[nodiscard]] std::optional<Json> chunk(const Json& msg) const;
    std::shared_ptr<State> state_;
};

} // namespace loa::harness::omp::rpc
