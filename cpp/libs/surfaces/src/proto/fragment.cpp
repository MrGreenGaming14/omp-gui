#include "loa/surfaces/proto/fragment.hpp"

#include <algorithm>
#include <limits>

#include "codec.hpp"
#include "loa/runtime/proto.hpp"

namespace loa::surfaces::proto {

namespace cs = loa::contracts::surface;

namespace {

// One fragment datagram; `header` set on fragment 0 only.
Bytes datagram(std::uint64_t seq, std::uint32_t index, std::uint32_t count, const pb::FrameHeader* header,
               std::span<const std::uint8_t> data) {
    pb::Datagram d;
    auto* f = d.mutable_fragment();
    f->set_seq(seq);
    f->set_index(index);
    f->set_count(count);
    if (header) *f->mutable_header() = *header;
    f->set_data(data.data(), data.size());
    return encode_to_vec(d);
}

Bytes join(std::vector<std::optional<Bytes>>& parts) {
    if (parts.size() == 1) return std::move(*parts.front());
    std::size_t total = 0;
    for (const auto& p : parts) total += p->size();
    Bytes data;
    data.reserve(total);
    for (const auto& p : parts) data.insert(data.end(), p->begin(), p->end());
    return data;
}

} // namespace

Result<void> fragment(const cs::Frame& frame, std::size_t max_datagram, const std::function<Result<void>(Bytes)>& emit) {
    pb::FrameHeader header;
    frame_header(header, frame);
    // Worst case index and count with empty data (omitted on the wire): add the
    // data tag, its length varint and the outer varint growth.
    const auto room = [&](const pb::FrameHeader* h) -> std::size_t {
        constexpr auto max32 = std::numeric_limits<std::uint32_t>::max();
        const auto empty = datagram(frame.seq, max32, max32, h, {}).size() + 1 +
                           2 * loa::runtime::proto::varint_size(max_datagram);
        return max_datagram > empty ? max_datagram - empty : 0;
    };
    const std::size_t first_room = room(&header);
    const std::size_t rest_room = room(nullptr);
    if (first_room == 0 || rest_room == 0) return std::unexpected(ProtoError::datagram_too_small(max_datagram));
    const std::size_t len = frame.data.size();
    const std::size_t count = len <= first_room ? 1 : 1 + (len - first_room + rest_room - 1) / rest_room;
    if (count > MAX_FRAGMENTS) return std::unexpected(ProtoError::frame_too_large(len, max_datagram));
    std::size_t start = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const std::size_t end = std::min(start + (index == 0 ? first_room : rest_room), len);
        const std::span<const std::uint8_t> slice(frame.data.data() + start, end - start);
        if (auto r = emit(datagram(frame.seq, index, static_cast<std::uint32_t>(count), index == 0 ? &header : nullptr, slice)); !r)
            return r;
        start = end;
    }
    return {};
}

Pushed Reassembler::push_datagram(std::span<const std::uint8_t> bytes) {
    auto decoded = decode<pb::Datagram>(bytes);
    if (!decoded || !decoded->has_fragment()) return {};
    return push_fragment(*decoded->mutable_fragment());
}

Pushed Reassembler::push_fragment(pb::Fragment& f) {
    const auto seq = f.seq(), index = std::uint64_t{f.index()}, count = std::uint64_t{f.count()};
    if (count == 0 || count > MAX_FRAGMENTS || index >= count || is_stale(seq) || (index == 0 && !f.has_header()))
        return {};
    auto it = std::ranges::find(pending_, seq, &Partial::seq);
    if (it == pending_.end()) {
        if (pending_.size() == MAX_PENDING) pending_.pop_front();
        auto pos = std::ranges::partition_point(pending_, [&](const Partial& p) { return p.seq < seq; });
        it = pending_.insert(pos, Partial{.seq = seq, .header = std::nullopt, .parts = std::vector<std::optional<Bytes>>(count), .have = 0});
    }
    Partial& partial = *it;
    if (partial.parts.size() != count || partial.parts[index]) return {};
    partial.parts[index] = Bytes(f.data().begin(), f.data().end());
    ++partial.have;
    if (index == 0) partial.header = into_frame(f.header(), {});
    if (partial.have < count) return {};
    Partial done = std::move(partial);
    pending_.erase(it);
    if (!done.header || !*done.header) return {};
    auto frame = std::move(**done.header);
    frame.data = join(done.parts);
    return push_frame(std::move(frame));
}

Pushed Reassembler::push_frame(cs::Frame frame) {
    if (is_stale(frame.seq)) return {};
    const bool lost = last_ && frame.seq > *last_ + 1;
    last_ = frame.seq;
    // Anything older still in reassembly is lost now.
    std::erase_if(pending_, [&](const Partial& p) { return p.seq <= frame.seq; });
    if (frame.keyframe) {
        awaiting_keyframe_ = false;
        return {.frame = std::move(frame), .request_keyframe = false};
    }
    const bool video = is_video(frame.encoding);
    awaiting_keyframe_ = awaiting_keyframe_ || (lost && video);
    Pushed out{.frame = std::nullopt, .request_keyframe = lost};
    if (!(video && awaiting_keyframe_)) out.frame = std::move(frame);
    return out;
}

} // namespace loa::surfaces::proto
