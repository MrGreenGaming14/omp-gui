#pragma once

// Live sessions: the single writer of each session (`SessionWriter`), its subscribers with lag
// detection, the registry of open sessions (`Bus`) and the protobuf wire form of patches.

#include <array>
#include <chrono>
#include <compare>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/bus/journal.hpp"
#include "loa/core/dom.hpp"
#include "loa/runtime/error.hpp"

namespace loa::bus {

// Id of a session, the `id` attribute of its `<session>`.
class SessionId {
  public:
    SessionId() = default;
    explicit SessionId(std::string id) : id_(std::make_shared<const std::string>(std::move(id))) {}
    SessionId(std::string_view id) : SessionId(std::string(id)) {}
    SessionId(const char* id) : SessionId(std::string(id)) {}

    [[nodiscard]] std::string_view as_str() const noexcept { return id_ ? std::string_view(*id_) : std::string_view{}; }
    [[nodiscard]] std::string str() const { return std::string(as_str()); }

    friend bool operator==(const SessionId& a, const SessionId& b) noexcept { return a.as_str() == b.as_str(); }
    friend auto operator<=>(const SessionId& a, const SessionId& b) noexcept { return a.as_str() <=> b.as_str(); }
    friend bool operator==(const SessionId& a, std::string_view b) noexcept { return a.as_str() == b; }
    friend auto operator<=>(const SessionId& a, std::string_view b) noexcept { return a.as_str() <=> b; }

  private:
    std::shared_ptr<const std::string> id_;
};

// A node's ed25519 public key (32 bytes), the identity the single-writer rule is checked
// against. Signing lives in `loa::trust`.
struct NodeKey {
    std::array<std::uint8_t, 32> bytes{};
    friend bool operator==(const NodeKey&, const NodeKey&) = default;
    friend auto operator<=>(const NodeKey&, const NodeKey&) = default;
};

struct Policy {
    // Undelivered events a subscriber may hold; one more marks it lagged (min 1).
    std::size_t capacity = 1;
    // Merge consecutive appends to one node while queued (views that need only the latest text).
    bool coalesce_appends = false;

    [[nodiscard]] static constexpr Policy every_patch(std::size_t capacity) { return {capacity, false}; }
    [[nodiscard]] static constexpr Policy coalescing(std::size_t capacity) { return {capacity, true}; }
};

// Consecutive appends to one node covering `first_seq..=last_seq`.
struct Appends {
    core::NodeId node;
    std::uint64_t first_seq = 0;
    std::uint64_t last_seq = 0;
    std::int64_t ts = 0;
    std::string text;
    friend bool operator==(const Appends&, const Appends&) = default;
};

namespace event {
struct Patch {
    std::shared_ptr<const core::Patch> patch;
};
// The subscriber fell behind and was detached; it resyncs from `resync_from`. Nothing follows.
struct Lagged {
    std::uint64_t resync_from = 0;
};
} // namespace event
using Event = std::variant<event::Patch, Appends, event::Lagged>;

// Applies a patch or merged appends to a DOM mirror; `false` for `Lagged`.
Result<bool> apply_to(Event&& event, core::Dom& dom);

struct Queue;

// One subscriber. Destroying it detaches it.
class Subscription {
  public:
    Subscription(Subscription&&) noexcept = default;
    Subscription& operator=(Subscription&&) noexcept;
    ~Subscription();

    [[nodiscard]] std::optional<Event> try_recv();
    // Waits up to `timeout` (forever when unset); `nullopt` on timeout or once ended.
    [[nodiscard]] std::optional<Event> recv(std::optional<std::chrono::milliseconds> timeout = {});
    // The session closed, or the subscriber lagged and got its notice.
    [[nodiscard]] bool ended() const;
    [[nodiscard]] std::size_t pending() const;

  private:
    friend class SessionWriter;
    explicit Subscription(std::shared_ptr<Queue> queue) : queue_(std::move(queue)) {}
    std::shared_ptr<Queue> queue_;
};

// Decides whether peer `requester` may make `draft` to `dom`. Called under the writer lock.
using Authorize = std::function<Result<>(const SessionId&, const NodeKey& requester, const core::Draft&,
                                         const core::Dom&)>;

struct WriterConfig {
    SessionId session;
    NodeKey owner; // orders this session's patches
    NodeKey local; // this node
    core::Dom dom; // the session so far
    std::unique_ptr<Journal> journal; // null: memory only
    Authorize authorize;
};

// The `PatchSink` of one live session. On the owner it orders local drafts and peer requests into
// one gap-free sequence; elsewhere it mirrors the owner's patches. Each patch is checked, journaled,
// applied and published under one lock; publishing never waits on a subscriber.
class SessionWriter final : public core::PatchSink {
  public:
    explicit SessionWriter(WriterConfig config);
    ~SessionWriter() override;
    SessionWriter(const SessionWriter&) = delete;
    SessionWriter& operator=(const SessionWriter&) = delete;

    [[nodiscard]] const SessionId& session() const noexcept { return session_; }
    [[nodiscard]] NodeKey owner() const noexcept { return owner_; }
    [[nodiscard]] bool is_writer() const noexcept { return owner_ == local_; }
    [[nodiscard]] std::uint64_t seq() const;
    template <class F>
    decltype(auto) with_dom(F&& read) const {
        std::scoped_lock lock(mutex_);
        return std::forward<F>(read)(static_cast<const core::Dom&>(dom_));
    }
    // Runs `f(Journal*)` under the writer lock (null when memory only).
    template <class F>
    decltype(auto) with_journal(F&& f) {
        std::scoped_lock lock(mutex_);
        return std::forward<F>(f)(journal_.get());
    }

    // The current DOM and a subscription starting right after it. `wake` runs on the committing
    // thread after each queued event (keep it cheap: post to your own loop).
    [[nodiscard]] std::pair<core::Dom, Subscription> subscribe(Policy policy, std::function<void()> wake = {});
    [[nodiscard]] std::pair<std::uint64_t, Subscription> subscribe_seq(Policy policy, std::function<void()> wake = {});

    // Orders a peer's change after `Authorize`; with `expected_seq`, refuses (`conflict`) unless
    // the owner still has the revision the peer saw.
    [[nodiscard]] Result<core::Patch> request(const NodeKey& requester, std::optional<std::uint64_t> expected_seq,
                                              core::Draft draft, std::int64_t ts);
    // Mirrors a patch the owner ordered (non-owners only, in sequence).
    [[nodiscard]] Result<> replicate(core::Patch patch);
    // Later commits fail with `closed`; subscriptions end after what they hold. Syncs the journal.
    void close();

    [[nodiscard]] Result<core::Patch> commit_at(core::Draft draft, std::int64_t ts) override;

  private:
    [[nodiscard]] Result<> writable() const;
    [[nodiscard]] Result<> store(const core::Patch& patch);
    std::optional<core::Patch> publish(core::Patch patch, bool keep);
    Subscription attach(Policy policy, std::function<void()> wake);
    void shut();

    SessionId session_;
    NodeKey owner_, local_;
    Authorize authorize_;
    mutable std::mutex mutex_;
    core::Dom dom_;
    std::unique_ptr<Journal> journal_;
    std::vector<std::shared_ptr<Queue>> subs_;
    bool closed_ = false;
};

// The live sessions of this node. Thread-safe.
class Bus {
  public:
    Bus() = default;
    Bus(const Bus&) = delete;
    Bus& operator=(const Bus&) = delete;

    // Starts the writer of a session; `already_exists` when open.
    [[nodiscard]] Result<std::shared_ptr<SessionWriter>> open(WriterConfig config);
    [[nodiscard]] std::shared_ptr<SessionWriter> get(std::string_view session) const;
    [[nodiscard]] std::vector<SessionId> ids() const;
    // Closes and forgets a session; returns its writer, or null.
    std::shared_ptr<SessionWriter> close(std::string_view session);

  private:
    mutable std::mutex mutex_;
    std::map<SessionId, std::shared_ptr<SessionWriter>, std::less<>> sessions_;
};

// Protobuf wire form (proto/bus.proto) for journals and peers.
using Bytes = std::vector<std::uint8_t>;
[[nodiscard]] Bytes encode_patch(const core::Patch& patch);
[[nodiscard]] Bytes encode_dom(const core::Dom& dom);
[[nodiscard]] Result<core::Patch> decode_patch(std::span<const std::uint8_t> bytes);
[[nodiscard]] Result<core::Dom> decode_dom(std::span<const std::uint8_t> bytes);

} // namespace loa::bus

template <>
struct std::hash<loa::bus::SessionId> {
    using is_transparent = void;
    std::size_t operator()(std::string_view id) const noexcept { return std::hash<std::string_view>{}(id); }
    std::size_t operator()(const loa::bus::SessionId& id) const noexcept { return (*this)(id.as_str()); }
};

template <>
struct std::hash<loa::bus::NodeKey> {
    std::size_t operator()(const loa::bus::NodeKey& key) const noexcept {
        return std::hash<std::string_view>{}(
            std::string_view(reinterpret_cast<const char*>(key.bytes.data()), key.bytes.size()));
    }
};
