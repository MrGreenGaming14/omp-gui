#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "loa/p2p/error.hpp"
#include "loa/trust/key.hpp"

namespace loa::p2p::quic {

using Key = std::array<std::uint8_t, 32>;

// `blake3::hash(input)`; `input` is at most 1024 bytes.
[[nodiscard]] Key blake3_hash(std::span<const std::uint8_t> input);
// `blake3::derive_key(context, material)`; both at most 1024 bytes.
[[nodiscard]] Key blake3_derive_key(std::string_view context, std::span<const std::uint8_t> material);

struct RelayUrl {
    bool tls = false;
    std::string host;
    std::string port;
    // The upgrade path: the URL's path joined with `relay` (iroh `RELAY_RELATIVE_PATH`).
    std::string path;

    // `http://` or `https://` URLs only, like iroh `RelayUrl`.
    static Result<RelayUrl> parse(std::string_view url);
};

class RelayClient {
  public:
    // A datagram from `from`; runs on the relay thread.
    using OnDatagram = std::function<void(const Key& from, std::vector<std::uint8_t> packet)>;

    RelayClient(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram);
    RelayClient(const RelayClient&) = delete;
    RelayClient& operator=(const RelayClient&) = delete;
    ~RelayClient();

    // Queues one QUIC packet for `to`; dropped while the queue is full.
    void send(const Key& to, std::span<const std::uint8_t> packet);
    void stop();

    struct Session;

  private:
    void run();
    void wake() const;
    void drain() const;

    RelayUrl url_;
    trust::NodeIdentity identity_;
    OnDatagram on_datagram_;
    int wake_ = -1; // eventfd: queued frames or stop
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::deque<std::vector<std::uint8_t>> queue_;
    std::thread thread_;
};

// Relay frame codec (iroh-relay `protos::{common,relay,handshake}`), exposed for tests.
namespace relay_frame {
inline constexpr std::uint8_t SERVER_CHALLENGE = 0, CLIENT_AUTH = 1, SERVER_CONFIRMS_AUTH = 2, SERVER_DENIES_AUTH = 3,
                              CLIENT_TO_RELAY_DATAGRAM = 4, RELAY_TO_CLIENT_DATAGRAM = 6,
                              RELAY_TO_CLIENT_DATAGRAM_BATCH = 7, PING = 9, PONG = 10;
// `ClientAuth`: the public key, then the signature of `blake3::derive_key(<domain>, challenge)`.
[[nodiscard]] std::vector<std::uint8_t> client_auth(const trust::NodeIdentity& identity, std::span<const std::uint8_t, 16> challenge);
[[nodiscard]] std::vector<std::uint8_t> datagram(const Key& to, std::span<const std::uint8_t> packet);
} // namespace relay_frame

} // namespace loa::p2p::quic
