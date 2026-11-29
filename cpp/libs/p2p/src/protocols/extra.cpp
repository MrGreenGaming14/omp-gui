#include "loa/p2p/protocols/extra.hpp"

#include <format>

#include "loa/p2p/auth.hpp"

namespace loa::p2p {

std::string protocol_label(std::string_view name, std::uint32_t version) { return std::format("{}/{}", name, version); }

namespace {

// Stream halves that keep their connection open.
class HeldSend final : public SendHalf {
  public:
    HeldSend(std::unique_ptr<SendHalf> half, Connection conn) : half_(std::move(half)), conn_(std::move(conn)) {}
    Result<> write_all(std::span<const std::uint8_t> data) override { return half_->write_all(data); }
    Result<> shutdown() override { return half_->shutdown(); }

  private:
    std::unique_ptr<SendHalf> half_;
    Connection conn_;
};

class HeldRecv final : public RecvHalf {
  public:
    HeldRecv(std::unique_ptr<RecvHalf> half, Connection conn) : half_(std::move(half)), conn_(std::move(conn)) {}
    Result<std::size_t> read(std::span<std::uint8_t> buf) override { return half_->read(buf); }

  private:
    std::unique_ptr<RecvHalf> half_;
    Connection conn_;
};

} // namespace

namespace extra {

Result<> serve(NodeHost& host, const Connection& conn, Stream stream, const AddedProtocol& protocol) {
    return guard([&] {
        const auto peer = conn->remote();
        must(wire::expect<wire::Frame>(*stream.recv));
        must(host.grants().challenge(peer, stream));
        const auto& [resource, action] = protocol.required;
        if (host.grants().covers(peer, resource, action)) {
            must(wire::ack<wire::Frame>(*stream.send, std::nullopt));
            return protocol.handler->serve(peer, std::move(stream));
        }
        const auto error = std::format("no grant for {} on this node", protocol.name);
        must(wire::ack<wire::Frame>(*stream.send, error));
        raise(NodeError::Kind::refused, error);
    });
}

Result<Stream> open(NodeHost& host, const NodeId& peer, std::string_view name, std::uint32_t version) {
    return guard([&] {
        auto conn = must(host.dial(peer, protocol_label(name, version)));
        auto stream = must(conn->open_stream());
        must(wire::send(*stream.send, wire::Frame{wire::Body(wire::Ack{})}));
        must(host.grants().present(peer, stream));
        must(wire::expect<wire::Frame>(*stream.recv));
        return Stream{std::make_unique<HeldSend>(std::move(stream.send), conn),
                      std::make_unique<HeldRecv>(std::move(stream.recv), conn)};
    });
}

} // namespace extra
} // namespace loa::p2p
