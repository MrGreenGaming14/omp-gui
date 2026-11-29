#pragma once

// `omp/surface/1`: a surface served over one connection (a reliable stream plus size-limited
// unreliable datagrams, as QUIC gives). Pixel frames go as datagram fragments (or on the stream
// without datagrams); documents go as checksummed chunks. Messages are protobuf-lite
// (proto/surface.proto). Errors: `closed`, `protocol`, `rejected`, `corrupt` (checksum), `io`.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

#include <asio/awaitable.hpp>

#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"

namespace loa::surfaces::proto {

namespace cs = loa::contracts::surface;
// The protocol runs as coroutines on the transport's executor.
template <typename T> using Awaitable = asio::awaitable<T>;
using Bytes = std::vector<std::uint8_t>;

inline constexpr std::uint32_t VERSION = 1;
inline constexpr std::uint32_t MAX_FRAGMENTS = 65'536;           // ~75 MiB at a 1200 byte datagram
inline constexpr std::size_t MAX_PENDING = 8;                    // frames reassembled at once
inline constexpr std::size_t MAX_STREAM_MESSAGE = 64 << 20;      // a whole frame without datagrams
inline constexpr std::size_t DOCUMENT_CHUNK = 64 * 1024;

enum class RejectCode : std::int32_t { Unspecified = 0, Version = 1, NotFound = 2, Unavailable = 3 };

[[nodiscard]] std::string_view encoding_name(cs::Encoding e) noexcept;
[[nodiscard]] bool is_video(cs::Encoding e) noexcept;

// The connection port (QUIC in production, `memory_pair` in tests). Reads are cancel safe.
class StreamReader {
  public:
    virtual ~StreamReader() = default;
    // At least one byte; 0 at a clean end of stream.
    [[nodiscard]] virtual Awaitable<Result<std::size_t>> read_some(std::span<std::uint8_t> into) = 0;
};
class StreamWriter {
  public:
    virtual ~StreamWriter() = default;
    [[nodiscard]] virtual Awaitable<Result<void>> write_all(std::span<const std::uint8_t> bytes) = 0;
    [[nodiscard]] virtual Awaitable<Result<void>> shutdown() = 0;
};
class Datagrams {
  public:
    virtual ~Datagrams() = default;
    // Largest datagram `send` accepts; none without datagrams (TCP fallback).
    [[nodiscard]] virtual std::optional<std::size_t> max_size() const = 0;
    // A full send buffer drops silently. `invalid_argument` when too large, `closed`, `unsupported`.
    virtual Result<void> send(Bytes datagram) = 0;
    [[nodiscard]] virtual Awaitable<Result<Bytes>> recv() = 0;
};
struct Transport {
    std::unique_ptr<StreamReader> reader;
    std::unique_ptr<StreamWriter> writer;
    std::shared_ptr<Datagrams> datagrams;
};

[[nodiscard]] std::pair<Transport, Transport> memory_pair(const asio::any_io_executor& executor,
                                                          std::optional<std::size_t> max_datagram);

// Splits `frame` into datagrams of at most `max_datagram` bytes; stops at the first `emit` error.
[[nodiscard]] Result<void> fragment(const cs::Frame& frame, std::size_t max_datagram, const std::function<Result<void>(Bytes)>& emit);

struct Pushed {
    std::optional<cs::Frame> frame;
    bool request_keyframe = false;
    friend bool operator==(const Pushed&, const Pushed&) = default;
};

// Viewer-side reassembly: nothing is resent; older or incomplete frames are dropped once a newer
// one completes, and a video loss skips to the next keyframe, asking for one.
class Reassembler {
  public:
    Pushed push_datagram(std::span<const std::uint8_t> datagram);
    Pushed push_frame(cs::Frame frame);

  private:
    struct Partial {
        std::uint64_t seq = 0;
        std::optional<std::optional<cs::Frame>> header; // inner none: unknown encoding
        std::vector<std::optional<Bytes>> parts;
        std::uint32_t have = 0;
    };
    std::optional<std::uint64_t> last_;
    std::deque<Partial> pending_;
    bool awaiting_keyframe_ = true;
};

// Serves `surface` on `transport` until either side closes.
[[nodiscard]] Awaitable<Result<void>> serve(std::shared_ptr<cs::Surface> surface, Transport transport);

struct ViewerOptions {
    std::vector<cs::Encoding> encodings; // the server closes rather than send any other
    std::uint64_t max_document = 512ULL << 20;
};

struct Resized {
    std::uint32_t width = 0, height = 0;
    friend bool operator==(const Resized&, const Resized&) = default;
};
using ViewerEvent = std::variant<cs::Frame, Resized>;

namespace detail {
struct Outbox;
struct Inbox;
struct Conn;
} // namespace detail

// Numbers inputs from 1; copies share the numbering. The stream ends when the last copy is gone.
class InputSender {
  public:
    explicit InputSender(std::shared_ptr<detail::Outbox> out) : out_(std::move(out)) {}
    // The seq frames echo in `Frame::input_seq`. Never blocks.
    Result<std::uint64_t> send(cs::Input input) const;
    Result<void> keyframe() const;
    Result<void> close(std::string reason) const;

  private:
    std::shared_ptr<detail::Outbox> out_;
};

class PixelViewer {
  public:
    PixelViewer(cs::SurfaceInfo info, std::optional<cs::StreamInfo> stream, std::shared_ptr<detail::Inbox> in, InputSender input);
    [[nodiscard]] const cs::SurfaceInfo& info() const noexcept { return info_; }
    [[nodiscard]] const std::optional<cs::StreamInfo>& stream() const noexcept { return stream_; }
    [[nodiscard]] InputSender input() const { return input_; }
    // `closed` when the server closes.
    [[nodiscard]] Awaitable<Result<ViewerEvent>> next_event();
    void close();

  private:
    cs::SurfaceInfo info_;
    std::optional<cs::StreamInfo> stream_;
    std::shared_ptr<detail::Inbox> in_;
    Reassembler reassembler_;
    InputSender input_;
};

class DocumentViewer {
  public:
    DocumentViewer(std::shared_ptr<detail::Conn> conn, std::uint64_t max) : conn_(std::move(conn)), max_(max) {}
    // Receives the file, checks length and checksum, and closes the session.
    [[nodiscard]] Awaitable<Result<cs::Document>> receive();

  private:
    std::shared_ptr<detail::Conn> conn_;
    std::uint64_t max_;
};

using Opened = std::variant<PixelViewer, DocumentViewer>;

[[nodiscard]] Awaitable<Result<Opened>> open(Transport transport, const cs::SurfaceUri& uri, ViewerOptions options);

} // namespace loa::surfaces::proto
