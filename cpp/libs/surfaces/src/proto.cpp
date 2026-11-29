#include "loa/surfaces/proto.hpp"

#include <asio.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>

#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/time.hpp"
#include "surface.pb.h"

namespace loa::surfaces::proto {

namespace {

// ---- contract <-> wire ----------------------------------------------------------------------

constexpr std::int32_t WIRE_PIXEL = 1, WIRE_DOCUMENT = 2;

std::int32_t enc_to_wire(cs::Encoding e) noexcept { return static_cast<std::int32_t>(e) + 1; }
std::optional<cs::Encoding> enc_from_wire(std::int32_t v) noexcept {
    if (v < 1 || v > enc_to_wire(cs::Encoding::Hevc)) return std::nullopt;
    return static_cast<cs::Encoding>(v - 1);
}
std::uint32_t mods_to_wire(cs::Modifiers m) noexcept {
    return unsigned(m.shift) | unsigned(m.ctrl) << 1U | unsigned(m.alt) << 2U | unsigned(m.meta) << 3U;
}
cs::Modifiers mods_from_wire(std::uint32_t b) noexcept { return {bool(b & 1U), bool(b & 2U), bool(b & 4U), bool(b & 8U)}; }

void header_to_wire(pb::FrameHeader& h, const cs::Frame& f) {
    h.set_seq(f.seq);
    h.set_captured_us(f.captured_us);
    h.set_input_seq(f.input_seq);
    h.set_width(f.width);
    h.set_height(f.height);
    h.set_region_x(f.region.x);
    h.set_region_y(f.region.y);
    h.set_region_width(f.region.width);
    h.set_region_height(f.region.height);
    h.set_encoding(enc_to_wire(f.encoding));
    h.set_keyframe(f.keyframe);
}

std::optional<cs::Frame> frame_from_wire(const pb::FrameHeader& h, std::string_view data) {
    auto enc = enc_from_wire(h.encoding());
    if (!enc) return std::nullopt;
    return cs::Frame{h.seq(), h.captured_us(), h.input_seq(), h.width(), h.height(),
                     {h.region_x(), h.region_y(), h.region_width(), h.region_height()}, *enc, h.keyframe(),
                     Bytes(data.begin(), data.end())};
}

void input_to_wire(pb::InputMsg& out, const cs::InputEvent& event) {
    out.set_seq(event.seq);
    out.set_sent_us(event.sent_us);
    std::visit([&](const auto& in) {
        using T = std::decay_t<decltype(in)>;
        if constexpr (std::is_same_v<T, cs::input::MouseMove>) {
            out.mutable_mouse_move()->set_x(in.x);
            out.mutable_mouse_move()->set_y(in.y);
        } else if constexpr (std::is_same_v<T, cs::input::MouseButton>) {
            auto* m = out.mutable_mouse_button();
            m->set_x(in.x);
            m->set_y(in.y);
            m->set_button(static_cast<std::int32_t>(in.button) + 1);
            m->set_pressed(in.pressed);
            m->set_modifiers(mods_to_wire(in.modifiers));
        } else if constexpr (std::is_same_v<T, cs::input::Scroll>) {
            auto* m = out.mutable_scroll();
            m->set_x(in.x);
            m->set_y(in.y);
            m->set_dx(in.dx);
            m->set_dy(in.dy);
            m->set_modifiers(mods_to_wire(in.modifiers));
        } else if constexpr (std::is_same_v<T, cs::input::Key>) {
            auto* m = out.mutable_key();
            m->set_key(in.key);
            m->set_code(in.code);
            m->set_pressed(in.pressed);
            m->set_modifiers(mods_to_wire(in.modifiers));
        } else if constexpr (std::is_same_v<T, cs::input::Text>) {
            out.mutable_text()->set_text(in.text);
        } else {
            out.mutable_resize()->set_width(in.width);
            out.mutable_resize()->set_height(in.height);
        }
    }, event.input);
}

std::optional<cs::InputEvent> input_from_wire(const pb::InputMsg& msg) {
    std::optional<cs::Input> in;
    switch (msg.kind_case()) {
    case pb::InputMsg::kMouseMove: in = cs::input::MouseMove{msg.mouse_move().x(), msg.mouse_move().y()}; break;
    case pb::InputMsg::kMouseButton: {
        const auto& m = msg.mouse_button();
        if (m.button() < 1 || m.button() > 5) return std::nullopt;
        in = cs::input::MouseButton{m.x(), m.y(), static_cast<cs::MouseButton>(m.button() - 1), m.pressed(), mods_from_wire(m.modifiers())};
        break;
    }
    case pb::InputMsg::kScroll: {
        const auto& m = msg.scroll();
        in = cs::input::Scroll{m.x(), m.y(), m.dx(), m.dy(), mods_from_wire(m.modifiers())};
        break;
    }
    case pb::InputMsg::kKey: in = cs::input::Key{msg.key().key(), msg.key().code(), msg.key().pressed(), mods_from_wire(msg.key().modifiers())}; break;
    case pb::InputMsg::kText: in = cs::input::Text{msg.text().text()}; break;
    case pb::InputMsg::kResize: in = cs::input::Resize{msg.resize().width(), msg.resize().height()}; break;
    case pb::InputMsg::KIND_NOT_SET: return std::nullopt;
    }
    return cs::InputEvent{msg.seq(), msg.sent_us(), std::move(*in)};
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

template <typename F>
pb::StreamMessage message(F&& fill) {
    pb::StreamMessage m;
    fill(m);
    return m;
}
pb::StreamMessage close_message(std::string reason) {
    return message([&](pb::StreamMessage& m) { m.mutable_close()->set_reason(std::move(reason)); });
}
std::unexpected<Error> violation(std::string what) { return fail(Errc::protocol, "protocol violation: " + what); }

// ---- queues ---------------------------------------------------------------------------------

// Level-triggered wake-up: `notify` never blocks and is remembered until the next `wait`.
class Signal {
  public:
    explicit Signal(const asio::any_io_executor& ex) : channel_(ex, 1) {}
    void notify() { channel_.try_send(asio::error_code{}); }
    asio::awaitable<bool> wait() { // false when cancelled
        auto [ec] = co_await channel_.async_receive(asio::as_tuple(asio::use_awaitable));
        co_return !ec;
    }

  private:
    asio::experimental::concurrent_channel<void(asio::error_code)> channel_;
};

// Unbounded multi-producer single-consumer queue; `pop` is cancel safe.
template <typename T>
class Mailbox {
  public:
    explicit Mailbox(const asio::any_io_executor& ex) : signal_(ex) {}
    bool push(T value) { // false once the receiver is gone
        {
            std::lock_guard lock(mutex_);
            if (receiver_gone_) return false;
            queue_.push_back(std::move(value));
        }
        signal_.notify();
        return true;
    }
    void close_senders() {
        {
            std::lock_guard lock(mutex_);
            senders_gone_ = true;
        }
        signal_.notify();
    }
    void close_receiver() {
        std::lock_guard lock(mutex_);
        receiver_gone_ = true;
        queue_.clear();
    }
    asio::awaitable<std::optional<T>> pop() { // none once drained after `close_senders`, or cancelled
        for (;;) {
            {
                std::lock_guard lock(mutex_);
                if (!queue_.empty()) {
                    T value = std::move(queue_.front());
                    queue_.pop_front();
                    co_return value;
                }
                if (senders_gone_) co_return std::nullopt;
            }
            if (!co_await signal_.wait()) co_return std::nullopt;
        }
    }

  private:
    std::mutex mutex_;
    std::deque<T> queue_;
    bool senders_gone_ = false, receiver_gone_ = false;
    Signal signal_;
};

// Runs one detached pump, cancelled when the guard is destroyed.
class Pump {
  public:
    template <typename A>
    Pump(const asio::any_io_executor& ex, A pump) : ex_(ex), signal_(std::make_shared<asio::cancellation_signal>()) {
        asio::co_spawn(ex_, std::move(pump), asio::bind_cancellation_slot(signal_->slot(), [s = signal_](std::exception_ptr) {}));
    }
    Pump(Pump&&) noexcept = default;
    ~Pump() {
        if (signal_) asio::post(ex_, [s = signal_] { s->emit(asio::cancellation_type::terminal); });
    }

  private:
    asio::any_io_executor ex_;
    std::shared_ptr<asio::cancellation_signal> signal_;
};

// ---- in-memory transport --------------------------------------------------------------------

struct Pipe { // one direction of a bounded duplex stream
    explicit Pipe(const asio::any_io_executor& ex) : readable(ex), writable(ex) {}
    static constexpr std::size_t CAPACITY = 256 * 1024;
    std::mutex mutex;
    std::deque<std::uint8_t> data;
    bool write_closed = false, read_closed = false;
    Signal readable, writable;
};

class PipeReader final : public StreamReader {
  public:
    explicit PipeReader(std::shared_ptr<Pipe> p) : p_(std::move(p)) {}
    ~PipeReader() override {
        {
            std::lock_guard lock(p_->mutex);
            p_->read_closed = true;
            p_->data.clear();
        }
        p_->writable.notify();
    }
    Awaitable<Result<std::size_t>> read_some(std::span<std::uint8_t> into) override {
        for (;;) {
            {
                std::lock_guard lock(p_->mutex);
                if (!p_->data.empty()) {
                    const auto n = std::min(into.size(), p_->data.size());
                    std::copy_n(p_->data.begin(), n, into.begin());
                    p_->data.erase(p_->data.begin(), p_->data.begin() + std::ptrdiff_t(n));
                    p_->writable.notify();
                    co_return n;
                }
                if (p_->write_closed) co_return std::size_t{0};
            }
            if (!co_await p_->readable.wait()) co_return fail(Errc::cancelled, "read cancelled");
        }
    }

  private:
    std::shared_ptr<Pipe> p_;
};

class PipeWriter final : public StreamWriter {
  public:
    explicit PipeWriter(std::shared_ptr<Pipe> p) : p_(std::move(p)) {}
    ~PipeWriter() override { close(); }
    Awaitable<Result<void>> write_all(std::span<const std::uint8_t> bytes) override {
        while (!bytes.empty()) {
            {
                std::lock_guard lock(p_->mutex);
                if (p_->read_closed || p_->write_closed) co_return fail(Errc::closed, "broken pipe");
                const auto n = std::min(bytes.size(), Pipe::CAPACITY - p_->data.size());
                if (n > 0) {
                    p_->data.insert(p_->data.end(), bytes.begin(), bytes.begin() + std::ptrdiff_t(n));
                    bytes = bytes.subspan(n);
                    p_->readable.notify();
                    continue;
                }
            }
            if (!co_await p_->writable.wait()) co_return fail(Errc::cancelled, "write cancelled");
        }
        co_return Result<void>{};
    }
    Awaitable<Result<void>> shutdown() override {
        close();
        co_return Result<void>{};
    }

  private:
    void close() {
        {
            std::lock_guard lock(p_->mutex);
            p_->write_closed = true;
        }
        p_->readable.notify();
    }
    std::shared_ptr<Pipe> p_;
};

using DatagramChannel = asio::experimental::concurrent_channel<void(asio::error_code, Bytes)>;

class MemoryDatagrams final : public Datagrams {
  public:
    MemoryDatagrams(std::optional<std::size_t> max, std::shared_ptr<DatagramChannel> tx, std::shared_ptr<DatagramChannel> rx)
        : max_(max), tx_(std::move(tx)), rx_(std::move(rx)) {}
    ~MemoryDatagrams() override { tx_->close(); }
    std::optional<std::size_t> max_size() const override { return max_; }
    Result<void> send(Bytes d) override {
        if (!max_) return fail(Errc::unsupported, "datagrams are not supported");
        if (d.size() > *max_) return fail(Errc::invalid_argument, std::format("datagram of {} bytes exceeds {}", d.size(), *max_));
        if (!tx_->is_open()) return fail(Errc::closed, "datagrams closed");
        (void)tx_->try_send(asio::error_code{}, std::move(d));
        return {};
    }
    Awaitable<Result<Bytes>> recv() override {
        if (!max_) co_return fail(Errc::unsupported, "datagrams are not supported");
        auto [ec, bytes] = co_await rx_->async_receive(asio::as_tuple(asio::use_awaitable));
        if (ec) co_return fail(Errc::closed, "datagrams closed");
        co_return std::move(bytes);
    }

  private:
    std::optional<std::size_t> max_;
    std::shared_ptr<DatagramChannel> tx_, rx_;
};

// ---- length delimited messages --------------------------------------------------------------

struct Prefix {
    std::size_t size;
    std::uint64_t len;
};
std::optional<Prefix> length_prefix(std::span<const std::uint8_t> b) {
    std::uint64_t len = 0;
    for (std::size_t i = 0; i < std::min<std::size_t>(b.size(), 10); ++i) {
        len |= std::uint64_t(b[i] & 0x7F) << (7 * i);
        if ((b[i] & 0x80) == 0) return Prefix{i + 1, len};
    }
    return std::nullopt;
}

using Next = Result<std::optional<pb::StreamMessage>>; // none at a clean end of stream

} // namespace

namespace detail {

// Both halves of the reliable stream. `next` is cancel safe.
struct Conn {
    Conn(std::unique_ptr<StreamReader> r, std::unique_ptr<StreamWriter> w) : reader(std::move(r)), writer(std::move(w)) {}
    std::unique_ptr<StreamReader> reader;
    std::unique_ptr<StreamWriter> writer;
    Bytes in, out;
    std::size_t start = 0, end = 0;

    Next buffered() {
        const std::span<const std::uint8_t> avail(in.data() + start, end - start);
        const auto prefix = length_prefix(avail);
        if (!prefix) {
            if (avail.size() >= 10) return violation("message length prefix is not a varint");
            return std::nullopt;
        }
        if (prefix->len > MAX_STREAM_MESSAGE) return fail(Errc::protocol, std::format("message of {} bytes is too large", prefix->len));
        if (avail.size() < prefix->size + prefix->len) return std::nullopt;
        pb::StreamMessage msg;
        const bool ok = msg.ParseFromArray(avail.data() + prefix->size, int(prefix->len));
        start += prefix->size + prefix->len;
        if (!ok) return fail(Errc::parse, "malformed message");
        return msg;
    }
    asio::awaitable<Next> next() {
        for (;;) {
            auto ready = buffered();
            if (!ready || *ready) co_return ready;
            std::size_t wanted = 8 * 1024;
            if (auto p = length_prefix({in.data() + start, end - start})) wanted = std::max<std::size_t>(wanted, p->size + p->len - (end - start));
            if (start > 0) { // compact; bytes only land past `end`, so a cancelled read loses nothing
                std::memmove(in.data(), in.data() + start, end - start);
                end -= start;
                start = 0;
            }
            if (in.size() - end < wanted) in.resize(end + wanted);
            auto n = co_await reader->read_some({in.data() + end, in.size() - end});
            if (!n) co_return std::unexpected(std::move(n).error());
            if (*n == 0) {
                if (end == start) co_return std::nullopt;
                co_return fail(Errc::io, "unexpected end of stream");
            }
            end += *n;
        }
    }
    // The next known body; `Close` and the end of stream are `closed` errors.
    asio::awaitable<Result<pb::StreamMessage>> body() {
        for (;;) {
            auto n = co_await next();
            if (!n) co_return std::unexpected(std::move(n).error());
            if (!*n) co_return fail(Errc::closed, "session closed: the peer ended the stream");
            if ((*n)->has_close()) co_return fail(Errc::closed, "session closed: " + (*n)->close().reason());
            if ((*n)->body_case() != pb::StreamMessage::BODY_NOT_SET) co_return std::move(**n);
        }
    }
    asio::awaitable<Result<void>> send(const pb::StreamMessage& msg) {
        const auto size = msg.ByteSizeLong();
        out.resize(google::protobuf::io::CodedOutputStream::VarintSize64(size) + size);
        auto* at = google::protobuf::io::CodedOutputStream::WriteVarint64ToArray(size, out.data());
        msg.SerializeWithCachedSizesToArray(at);
        co_return co_await writer->write_all(out);
    }
    asio::awaitable<Result<void>> finish() { co_return co_await writer->shutdown(); }
};

struct Outbox { // the viewer's outgoing messages; the last sender gone ends the stream
    explicit Outbox(std::shared_ptr<Mailbox<pb::StreamMessage>> b) : box(std::move(b)) {}
    ~Outbox() { box->close_senders(); }
    std::mutex mutex;
    std::uint64_t seq = 1;
    std::shared_ptr<Mailbox<pb::StreamMessage>> box;
};

using Item = std::variant<Next, Result<Bytes>>; // a stream message or a datagram

struct Inbox {
    explicit Inbox(const asio::any_io_executor& ex) : box(std::make_shared<Mailbox<Item>>(ex)) {}
    ~Inbox() { box->close_receiver(); }
    std::shared_ptr<Mailbox<Item>> box;
    std::vector<Pump> pumps;
};

} // namespace detail

namespace {

// Pushes stream messages into `box` (as alternative 0) until the stream ends or fails.
template <typename Event>
asio::awaitable<void> read_pump(std::shared_ptr<detail::Conn> conn, std::shared_ptr<Mailbox<Event>> box) {
    for (;;) {
        Next next = co_await conn->next();
        const bool last = !next || !*next;
        if (!box->push(Event(std::in_place_index<0>, std::move(next))) || last) co_return;
    }
}

Bytes datagram(std::uint64_t seq, std::uint32_t index, std::uint32_t count, const pb::FrameHeader* header, std::span<const std::uint8_t> data) {
    pb::Fragment f;
    f.set_seq(seq);
    f.set_index(index);
    f.set_count(count);
    if (header) *f.mutable_header() = *header;
    f.set_data(data.data(), data.size());
    Bytes out(f.ByteSizeLong());
    f.SerializeWithCachedSizesToArray(out.data());
    return out;
}

} // namespace

std::string_view encoding_name(cs::Encoding e) noexcept {
    static constexpr std::string_view NAMES[]{"Rgba", "Jpeg", "Png", "H264", "Hevc"};
    return NAMES[static_cast<std::size_t>(e)];
}

bool is_video(cs::Encoding e) noexcept { return e == cs::Encoding::H264 || e == cs::Encoding::Hevc; }

std::pair<Transport, Transport> memory_pair(const asio::any_io_executor& ex, std::optional<std::size_t> max_datagram) {
    auto ab = std::make_shared<Pipe>(ex), ba = std::make_shared<Pipe>(ex);
    auto atx = std::make_shared<DatagramChannel>(ex, 1024), btx = std::make_shared<DatagramChannel>(ex, 1024);
    return {Transport{std::make_unique<PipeReader>(ba), std::make_unique<PipeWriter>(ab), std::make_shared<MemoryDatagrams>(max_datagram, atx, btx)},
            Transport{std::make_unique<PipeReader>(ab), std::make_unique<PipeWriter>(ba), std::make_shared<MemoryDatagrams>(max_datagram, btx, atx)}};
}

// ---- fragments ------------------------------------------------------------------------------

Result<void> fragment(const cs::Frame& frame, std::size_t max_datagram, const std::function<Result<void>(Bytes)>& emit) {
    pb::FrameHeader header;
    header_to_wire(header, frame);
    // Worst case index/count with empty data, plus the data tag and length varint.
    const auto room = [&](const pb::FrameHeader* h) -> std::size_t {
        constexpr auto max32 = std::numeric_limits<std::uint32_t>::max();
        const auto empty = datagram(frame.seq, max32, max32, h, {}).size() + 1 +
                           google::protobuf::io::CodedOutputStream::VarintSize64(max_datagram);
        return max_datagram > empty ? max_datagram - empty : 0;
    };
    const std::size_t first = room(&header), rest = room(nullptr), len = frame.data.size();
    if (first == 0 || rest == 0) return fail(Errc::invalid_argument, std::format("datagrams of {} bytes are too small", max_datagram));
    const std::size_t count = len <= first ? 1 : 1 + (len - first + rest - 1) / rest;
    if (count > MAX_FRAGMENTS) return fail(Errc::invalid_argument, std::format("frame of {} bytes needs too many datagrams", len));
    for (std::size_t index = 0, start = 0; index < count; ++index) {
        const std::size_t stop = std::min(start + (index == 0 ? first : rest), len);
        auto d = datagram(frame.seq, std::uint32_t(index), std::uint32_t(count), index == 0 ? &header : nullptr,
                          {frame.data.data() + start, stop - start});
        if (auto r = emit(std::move(d)); !r) return r;
        start = stop;
    }
    return {};
}

Pushed Reassembler::push_datagram(std::span<const std::uint8_t> bytes) {
    pb::Fragment f;
    if (!f.ParseFromArray(bytes.data(), int(bytes.size()))) return {};
    const std::uint64_t seq = f.seq(), index = f.index(), count = f.count();
    if (count == 0 || count > MAX_FRAGMENTS || index >= count || (last_ && seq <= *last_) || (index == 0 && !f.has_header())) return {};
    auto it = std::ranges::find(pending_, seq, &Partial::seq);
    if (it == pending_.end()) {
        if (pending_.size() == MAX_PENDING) pending_.pop_front();
        auto pos = std::ranges::partition_point(pending_, [&](const Partial& p) { return p.seq < seq; });
        it = pending_.insert(pos, Partial{seq, std::nullopt, std::vector<std::optional<Bytes>>(count), 0});
    }
    Partial& part = *it;
    if (part.parts.size() != count || part.parts[index]) return {};
    part.parts[index] = Bytes(f.data().begin(), f.data().end());
    if (index == 0) part.header = frame_from_wire(f.header(), {});
    if (++part.have < count) return {};
    Partial done = std::move(part);
    pending_.erase(it);
    if (!done.header || !*done.header) return {};
    auto frame = std::move(**done.header);
    for (auto& p : done.parts) frame.data.insert(frame.data.end(), p->begin(), p->end());
    return push_frame(std::move(frame));
}

Pushed Reassembler::push_frame(cs::Frame frame) {
    if (last_ && frame.seq <= *last_) return {};
    const bool lost = last_ && frame.seq > *last_ + 1;
    last_ = frame.seq;
    std::erase_if(pending_, [&](const Partial& p) { return p.seq <= frame.seq; });
    if (frame.keyframe) {
        awaiting_keyframe_ = false;
        return {std::move(frame), false};
    }
    const bool video = is_video(frame.encoding);
    awaiting_keyframe_ = awaiting_keyframe_ || (lost && video);
    Pushed out{std::nullopt, lost};
    if (!(video && awaiting_keyframe_)) out.frame = std::move(frame);
    return out;
}

// ---- server ---------------------------------------------------------------------------------

namespace {

struct FrameEvent {
    cs::Result<std::shared_ptr<const cs::Frame>> frame;
    std::uint64_t lagged = 0;
};
using ServerEvent = std::variant<Next, FrameEvent>;

class Session {
  public:
    explicit Session(Transport t) : conn_(std::make_shared<detail::Conn>(std::move(t.reader), std::move(t.writer))), datagrams_(std::move(t.datagrams)) {}

    // None if the viewer left or its version was rejected.
    asio::awaitable<Result<std::optional<pb::Open>>> read_open() {
        for (;;) {
            auto msg = co_await conn_->next();
            if (!msg) co_return std::unexpected(std::move(msg).error());
            if (!*msg) co_return std::nullopt;
            if ((*msg)->body_case() == pb::StreamMessage::BODY_NOT_SET) continue;
            if (!(*msg)->has_open()) co_return co_await abort("expected Open");
            if ((*msg)->open().version() != 0) co_return std::move(*(*msg)->mutable_open());
            auto r = co_await reject(RejectCode::Version, std::format("protocol version 0 is not supported, this server speaks {}", VERSION));
            if (!r) co_return std::unexpected(std::move(r).error());
            co_return std::nullopt;
        }
    }

    asio::awaitable<Result<void>> reject(RejectCode code, std::string reason) {
        auto msg = message([&](pb::StreamMessage& m) {
            m.mutable_reject()->set_code(static_cast<std::int32_t>(code));
            m.mutable_reject()->set_reason(std::move(reason));
        });
        if (auto r = co_await conn_->send(msg); !r) co_return r;
        co_return co_await conn_->finish();
    }

    asio::awaitable<Result<void>> run(std::shared_ptr<cs::Surface> surface, pb::Open open) {
        const auto info = surface->info();
        const bool pixel = info.mode == cs::SurfaceMode::Pixel;
        const bool datagrams = pixel && datagrams_->max_size().has_value();
        std::vector<cs::Encoding> encodings;
        for (auto e : open.encodings())
            if (auto enc = enc_from_wire(e)) encodings.push_back(*enc);
        std::shared_ptr<cs::FrameReceiver> frames; // subscribed before Accept so no frame is missed
        std::optional<cs::StreamInfo> stream;
        if (pixel) {
            auto subscribed = surface->frames();
            if (!subscribed) co_return std::unexpected(subscribed.error());
            frames = std::move(*subscribed);
            auto negotiated = co_await runtime::offload([&] { return surface->negotiate(encodings); });
            if (!negotiated) co_return std::unexpected(negotiated.error());
            stream = std::move(*negotiated);
        }
        auto accept = message([&](pb::StreamMessage& m) {
            auto* a = m.mutable_accept();
            a->set_version(std::min(open.version(), VERSION));
            auto* i = a->mutable_info();
            i->set_uri(info.uri.as_str());
            i->set_name(info.name);
            i->set_width(info.width);
            i->set_height(info.height);
            i->set_mode(pixel ? WIRE_PIXEL : WIRE_DOCUMENT);
            if (info.mime) i->set_mime(*info.mime);
            a->set_datagrams(datagrams);
            if (stream) {
                a->mutable_stream()->set_encoding(enc_to_wire(stream->encoding));
                a->mutable_stream()->set_encoder(stream->encoder);
                a->mutable_stream()->set_hardware(stream->hardware);
            }
        });
        if (auto r = co_await conn_->send(accept); !r) co_return r;
        if (frames) co_return co_await serve_pixels(std::move(surface), std::move(frames), std::move(encodings), datagrams, info);
        co_return co_await serve_document(std::move(surface));
    }

  private:
    asio::awaitable<std::unexpected<Error>> abort(std::string what) {
        (void)co_await conn_->send(close_message("protocol violation: " + what)); // the viewer may be gone
        co_return violation(std::move(what));
    }

    // Input and keyframe requests from the viewer; false when the session ends cleanly.
    asio::awaitable<Result<bool>> on_message(cs::Surface& surface, Next& next) {
        if (!next) co_return std::unexpected(std::move(next).error());
        if (!*next) co_return false;
        switch ((*next)->body_case()) {
        case pb::StreamMessage::BODY_NOT_SET: co_return true;
        case pb::StreamMessage::kInput:
            if (auto ev = input_from_wire((*next)->input()))
                if (auto r = co_await runtime::offload([&] { return surface.input(std::move(*ev)); }); !r) co_return std::unexpected(r.error());
            co_return true;
        case pb::StreamMessage::kKeyframeRequest:
            if (auto r = co_await runtime::offload([&] { return surface.request_keyframe(); }); !r) co_return std::unexpected(r.error());
            co_return true;
        case pb::StreamMessage::kClose: co_return false;
        default: co_return co_await abort("unexpected message in pixel mode");
        }
    }

    // False when the session ends cleanly.
    asio::awaitable<Result<bool>> on_frame(cs::Surface& surface, FrameEvent& got, const std::vector<cs::Encoding>& encodings,
                                           bool use_datagrams, std::pair<std::uint32_t, std::uint32_t>& size) {
        if (got.lagged > 0) // deltas can't be decoded until a keyframe
            if (auto r = co_await runtime::offload([&] { return surface.request_keyframe(); }); !r) co_return std::unexpected(r.error());
        if (!got.frame) {
            if (auto r = co_await conn_->send(close_message("the surface closed")); !r) co_return std::unexpected(std::move(r).error());
            if (auto r = co_await conn_->finish(); !r) co_return std::unexpected(std::move(r).error());
            co_return false;
        }
        const cs::Frame& frame = **got.frame;
        if (std::ranges::find(encodings, frame.encoding) == encodings.end()) {
            auto reason = std::format("the viewer can't decode {} frames", encoding_name(frame.encoding));
            (void)co_await conn_->send(close_message(reason));
            co_return fail(Errc::closed, "session closed: " + reason);
        }
        if (size != std::pair{frame.width, frame.height}) {
            size = {frame.width, frame.height};
            auto resize = message([&](pb::StreamMessage& m) {
                m.mutable_resize()->set_width(size.first);
                m.mutable_resize()->set_height(size.second);
            });
            if (auto r = co_await conn_->send(resize); !r) co_return std::unexpected(std::move(r).error());
        }
        if (!use_datagrams) {
            auto msg = message([&](pb::StreamMessage& m) {
                header_to_wire(*m.mutable_frame()->mutable_header(), frame);
                m.mutable_frame()->set_data(frame.data.data(), frame.data.size());
            });
            if (auto r = co_await conn_->send(msg); !r) co_return std::unexpected(std::move(r).error());
            co_return true;
        }
        auto sent = fragment(frame, *datagrams_->max_size(), [this](Bytes d) { return datagrams_->send(std::move(d)); });
        if (sent || sent.error().code == Errc::invalid_argument) co_return true; // the path shrank: the next frame is cut to fit
        if (sent.error().code == Errc::closed) co_return false;
        co_return std::unexpected(std::move(sent).error());
    }

    asio::awaitable<Result<void>> serve_pixels(std::shared_ptr<cs::Surface> surface, std::shared_ptr<cs::FrameReceiver> frames,
                                               std::vector<cs::Encoding> encodings, bool datagrams, const cs::SurfaceInfo& info) {
        if (auto r = co_await runtime::offload([&] { return surface->request_keyframe(); }); !r) co_return std::unexpected(r.error());
        auto ex = co_await asio::this_coro::executor;
        auto box = std::make_shared<Mailbox<ServerEvent>>(ex);
        Pump reading(ex, read_pump<ServerEvent>(conn_, box));
        Pump framing(ex, [](std::shared_ptr<cs::FrameReceiver> rx, std::shared_ptr<Mailbox<ServerEvent>> b) -> asio::awaitable<void> {
            for (;;) {
                auto frame = co_await runtime::offload([&] { return rx->recv(std::chrono::milliseconds(250)); });
                if (frame && !*frame) continue; // nothing yet
                const bool last = !frame.has_value();
                if (!b->push(ServerEvent(std::in_place_index<1>, FrameEvent{std::move(frame), rx->take_lagged()})) || last) co_return;
            }
        }(std::move(frames), box));
        struct Closer {
            std::shared_ptr<Mailbox<ServerEvent>> box;
            ~Closer() { box->close_receiver(); }
        } closer{box};
        std::pair size{info.width, info.height};
        for (;;) {
            auto event = co_await box->pop();
            if (!event) co_return Result<void>{};
            auto go = event->index() == 0 ? co_await on_message(*surface, std::get<0>(*event))
                                          : co_await on_frame(*surface, std::get<1>(*event), encodings, datagrams, size);
            if (!go) co_return std::unexpected(std::move(go).error());
            if (!*go) co_return Result<void>{};
        }
    }

    // Sends the file once, then waits for the viewer to close.
    asio::awaitable<Result<void>> serve_document(std::shared_ptr<cs::Surface> surface) {
        auto doc = co_await runtime::offload([&] { return surface->document(); });
        if (!doc) co_return std::unexpected(doc.error());
        const auto& data = doc->data;
        auto header = message([&](pb::StreamMessage& m) {
            auto* h = m.mutable_document_header();
            h->set_name(doc->name);
            h->set_mime(doc->mime);
            h->set_length(data.size());
            h->set_crc32(crc32_of(data));
        });
        if (auto r = co_await conn_->send(header); !r) co_return r;
        for (std::size_t off = 0; off < data.size(); off += DOCUMENT_CHUNK) {
            auto chunk = message([&](pb::StreamMessage& m) {
                m.mutable_document_chunk()->set_offset(off);
                m.mutable_document_chunk()->set_data(data.data() + off, std::min(DOCUMENT_CHUNK, data.size() - off));
            });
            if (auto r = co_await conn_->send(chunk); !r) co_return r;
        }
        for (;;) {
            auto msg = co_await conn_->next();
            if (!msg) co_return std::unexpected(std::move(msg).error());
            if (!*msg) co_return Result<void>{};
            if ((*msg)->body_case() == pb::StreamMessage::BODY_NOT_SET) continue;
            if ((*msg)->has_close()) co_return co_await conn_->finish();
            co_return co_await abort("unexpected message in document mode");
        }
    }

    std::shared_ptr<detail::Conn> conn_;
    std::shared_ptr<Datagrams> datagrams_;
};

} // namespace

Awaitable<Result<void>> serve(std::shared_ptr<cs::Surface> surface, Transport transport) {
    Session session(std::move(transport));
    auto open = co_await session.read_open();
    if (!open) co_return std::unexpected(std::move(open).error());
    if (!*open) co_return Result<void>{};
    const auto uri = surface->info().uri;
    if ((*open)->uri() != uri.as_str())
        co_return co_await session.reject(RejectCode::NotFound, std::format("this connection serves {}", uri.as_str()));
    co_return co_await session.run(std::move(surface), std::move(**open));
}

// ---- viewer ---------------------------------------------------------------------------------

Result<std::uint64_t> InputSender::send(cs::Input input) const {
    std::lock_guard lock(out_->mutex);
    const auto seq = out_->seq;
    const cs::InputEvent event{seq, runtime::time::now_us(), std::move(input)};
    if (!out_->box->push(message([&](pb::StreamMessage& m) { input_to_wire(*m.mutable_input(), event); })))
        return fail(Errc::closed, "session closed: the session ended");
    ++out_->seq;
    return seq;
}

Result<void> InputSender::keyframe() const {
    if (!out_->box->push(message([](pb::StreamMessage& m) { m.mutable_keyframe_request(); }))) return fail(Errc::closed, "session closed");
    return {};
}

Result<void> InputSender::close(std::string reason) const {
    if (!out_->box->push(close_message(std::move(reason)))) return fail(Errc::closed, "session closed");
    return {};
}

PixelViewer::PixelViewer(cs::SurfaceInfo info, std::optional<cs::StreamInfo> stream, std::shared_ptr<detail::Inbox> in, InputSender input)
    : info_(std::move(info)), stream_(std::move(stream)), in_(std::move(in)), input_(std::move(input)) {}

void PixelViewer::close() { (void)input_.close("the viewer closed"); }

Awaitable<Result<ViewerEvent>> PixelViewer::next_event() {
    for (;;) {
        auto item = co_await in_->box->pop();
        if (!item) co_return fail(Errc::closed, "session closed: the viewer closed");
        Pushed pushed;
        if (auto* d = std::get_if<1>(&*item)) {
            if (!*d) co_return std::unexpected(std::move(*d).error());
            pushed = reassembler_.push_datagram(**d);
        } else {
            auto& next = std::get<0>(*item);
            if (!next) co_return std::unexpected(std::move(next).error());
            if (!*next) co_return fail(Errc::closed, "session closed: the server ended the stream");
            const auto& msg = **next;
            if (msg.has_close()) co_return fail(Errc::closed, "session closed: " + msg.close().reason());
            if (msg.has_resize()) co_return ViewerEvent(Resized{msg.resize().width(), msg.resize().height()});
            if (msg.body_case() == pb::StreamMessage::BODY_NOT_SET) continue;
            if (!msg.has_frame()) co_return violation("unexpected message in pixel mode");
            if (!msg.frame().has_header()) co_return violation("Frame without header");
            auto decoded = frame_from_wire(msg.frame().header(), msg.frame().data());
            if (!decoded) continue; // unknown encoding: lost
            pushed = reassembler_.push_frame(std::move(*decoded));
        }
        if (pushed.request_keyframe)
            if (auto r = input_.keyframe(); !r) co_return std::unexpected(std::move(r).error());
        if (pushed.frame) co_return ViewerEvent(std::move(*pushed.frame));
    }
}

Awaitable<Result<cs::Document>> DocumentViewer::receive() {
    auto first = co_await conn_->body();
    if (!first) co_return std::unexpected(std::move(first).error());
    if (!first->has_document_header()) co_return violation("expected DocumentHeader");
    auto& header = *first->mutable_document_header();
    if (header.length() > max_) {
        auto reason = std::format("document of {} bytes exceeds the {} byte limit", header.length(), max_);
        (void)co_await conn_->send(close_message(reason));
        co_return fail(Errc::invalid_argument, reason);
    }
    Bytes data;
    data.reserve(std::size_t(header.length()));
    while (data.size() < header.length()) {
        auto next = co_await conn_->body();
        if (!next) co_return std::unexpected(std::move(next).error());
        if (!next->has_document_chunk()) co_return violation("expected DocumentChunk");
        const auto& chunk = next->document_chunk();
        if (chunk.offset() != data.size() || data.size() + chunk.data().size() > header.length())
            co_return violation("document chunk out of place");
        data.insert(data.end(), chunk.data().begin(), chunk.data().end());
    }
    if (crc32_of(data) != header.crc32()) co_return fail(Errc::corrupt, "document checksum mismatch");
    if (auto r = co_await conn_->send(close_message("received")); !r) co_return std::unexpected(std::move(r).error());
    if (auto r = co_await conn_->finish(); !r) co_return std::unexpected(std::move(r).error());
    co_return cs::Document{std::move(*header.mutable_name()), std::move(*header.mutable_mime()), std::move(data)};
}

namespace {

Result<cs::SurfaceInfo> accepted_info(const pb::StreamMessage& reply, const cs::SurfaceUri& uri) {
    if (reply.has_reject()) {
        const auto code = reply.reject().code();
        return fail(Errc::rejected, std::format("rejected ({}): {}", code >= 0 && code <= 3 ? code : 0, reply.reject().reason()));
    }
    if (!reply.has_accept()) return violation("expected Accept or Reject");
    const auto& a = reply.accept();
    if (a.version() == 0) return violation("the server accepted with protocol version 0");
    if (!a.has_info()) return violation("Accept without surface info");
    const auto& m = a.info();
    if (m.mode() != WIRE_PIXEL && m.mode() != WIRE_DOCUMENT) return violation(std::format("unknown surface mode {}", m.mode()));
    auto parsed = cs::SurfaceUri::parse(m.uri());
    if (!parsed) return std::unexpected(parsed.error());
    if (*parsed != uri) return violation(std::format("asked for {}, the server opened {}", uri.as_str(), parsed->as_str()));
    return cs::SurfaceInfo{std::move(*parsed), m.name(), m.width(), m.height(),
                           m.mode() == WIRE_PIXEL ? cs::SurfaceMode::Pixel : cs::SurfaceMode::Document,
                           m.has_mime() ? std::optional(m.mime()) : std::nullopt};
}

asio::awaitable<void> write_loop(std::shared_ptr<detail::Conn> conn, std::shared_ptr<Mailbox<pb::StreamMessage>> rx) {
    while (auto msg = co_await rx->pop()) {
        const bool close = msg->has_close();
        if (!co_await conn->send(*msg)) break;
        if (close) break;
    }
    rx->close_receiver();
    (void)co_await conn->finish();
}

} // namespace

Awaitable<Result<Opened>> open(Transport transport, const cs::SurfaceUri& uri, ViewerOptions options) {
    auto conn = std::make_shared<detail::Conn>(std::move(transport.reader), std::move(transport.writer));
    auto hello = message([&](pb::StreamMessage& m) {
        auto* o = m.mutable_open();
        o->set_version(VERSION);
        o->set_uri(uri.as_str());
        for (auto e : options.encodings) o->add_encodings(enc_to_wire(e));
    });
    if (auto r = co_await conn->send(hello); !r) co_return std::unexpected(std::move(r).error());
    auto reply = co_await conn->body();
    if (!reply) co_return std::unexpected(std::move(reply).error());
    auto info = accepted_info(*reply, uri);
    if (!info) co_return std::unexpected(std::move(info).error());
    if (info->mode == cs::SurfaceMode::Document) co_return Opened(std::in_place_type<DocumentViewer>, std::move(conn), options.max_document);

    const auto& accept = reply->accept();
    auto ex = co_await asio::this_coro::executor;
    auto out = std::make_shared<Mailbox<pb::StreamMessage>>(ex);
    auto in = std::make_shared<detail::Inbox>(ex);
    in->pumps.emplace_back(ex, read_pump<detail::Item>(conn, in->box));
    asio::co_spawn(ex, write_loop(conn, out), asio::detached);
    if (accept.datagrams())
        in->pumps.emplace_back(ex, [](std::shared_ptr<Datagrams> d, std::shared_ptr<Mailbox<detail::Item>> box) -> asio::awaitable<void> {
            for (;;) {
                auto next = co_await d->recv();
                const bool last = !next.has_value();
                if (!box->push(detail::Item(std::in_place_index<1>, std::move(next))) || last) co_return;
            }
        }(std::move(transport.datagrams), in->box));
    std::optional<cs::StreamInfo> stream;
    if (accept.has_stream())
        if (auto enc = enc_from_wire(accept.stream().encoding()))
            stream = cs::StreamInfo{*enc, accept.stream().encoder(), accept.stream().hardware()};
    co_return Opened(std::in_place_type<PixelViewer>, std::move(*info), std::move(stream), std::move(in),
                     InputSender(std::make_shared<detail::Outbox>(std::move(out))));
}

} // namespace loa::surfaces::proto
