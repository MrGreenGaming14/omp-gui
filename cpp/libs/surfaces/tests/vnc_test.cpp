// RFB against a scripted server on loopback, plus the pure protocol tables.

#include "loa/surfaces/vnc.hpp"
#include "loa/runtime/executor.hpp"
#include "support.hpp"

namespace vnc = loa::surfaces::vnc;
using asio::ip::tcp;

namespace {

// Plays the server side of one connection on its own thread; `script` gets the blocking socket.
struct FakeServer {
    asio::io_context io;
    tcp::acceptor acceptor{io, tcp::endpoint(asio::ip::address_v4::loopback(), 0)};
    std::thread thread;
    explicit FakeServer(std::function<void(tcp::socket&)> script) {
        thread = std::thread([this, script = std::move(script)] {
            tcp::socket s(io);
            acceptor.accept(s);
            try {
                script(s);
            } catch (const std::exception&) {
            }
        });
    }
    ~FakeServer() { thread.join(); }
    std::string address() const { return "127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()); }
};

cs::Bytes take(tcp::socket& s, std::size_t n) {
    cs::Bytes b(n);
    asio::read(s, asio::buffer(b));
    return b;
}
void put(tcp::socket& s, cs::Bytes b) { asio::write(s, asio::buffer(b)); }

// Version 3.8, the given security, ServerInit 4x2 "desk", then one raw red update.
void handshake(tcp::socket& s, bool auth, const std::string& password) {
    put(s, {'R', 'F', 'B', ' ', '0', '0', '3', '.', '0', '0', '8', '\n'});
    take(s, 12);
    put(s, {1, std::uint8_t(auth ? 2 : 1)});
    CHECK(take(s, 1)[0] == (auth ? 2 : 1));
    if (auth) {
        std::array<std::uint8_t, 16> challenge{};
        for (std::size_t i = 0; i < 16; ++i) challenge[i] = std::uint8_t(i * 7);
        put(s, {challenge.begin(), challenge.end()});
        const auto expected = vnc::vnc_response({reinterpret_cast<const std::uint8_t*>(password.data()), password.size()}, challenge);
        CHECK(take(s, 16) == cs::Bytes(expected.begin(), expected.end()));
    }
    put(s, {0, 0, 0, 0}); // security result: ok
    take(s, 1);           // ClientInit
    cs::Bytes init{0, 4, 0, 2};
    init.resize(20);
    init.insert(init.end(), {0, 0, 0, 4, 'd', 'e', 's', 'k'});
    put(s, init);
    take(s, 20 + 32 + 10); // pixel format, encodings, update request
    cs::Bytes update{0, 0, 0, 1, 0, 0, 0, 0, 0, 4, 0, 2, 0, 0, 0, 0};
    for (int i = 0; i < 8; ++i) update.insert(update.end(), {255, 0, 0, 0});
    put(s, update);
}

} // namespace

TEST_CASE("RFB handshake, frames and input against a scripted server") {
    for (const bool auth : {false, true}) {
        SUBCASE(auth ? "vnc auth" : "no auth") {
            cs::Bytes key_event;
            FakeServer server([&](tcp::socket& s) {
                handshake(s, auth, "secret");
                take(s, 10); // the update request after the update
                key_event = take(s, 8);
            });
            {
                loa::runtime::Executor exec(1);
                auto surface = vnc::RfbSurface::connect(exec, test::uri("vm", "x"), {"x", server.address()},
                                                        [](std::string_view) { return std::optional<std::string>("secret"); }, {});
                REQUIRE_MESSAGE(surface, surface.error().msg);
                auto frames = (*surface)->frames();
                REQUIRE(frames);
                auto info = (*surface)->info();
                CHECK(info.name == "desk");
                CHECK(info.width == 4);
                CHECK((*surface)->request_keyframe());
                const auto timeout = std::chrono::seconds(5);
                auto frame = (*frames)->recv(timeout); // the black picture of ServerInit may come first
                for (int i = 0; i < 3 && frame && *frame && (*frame)->data[0] != 255; ++i) frame = (*frames)->recv(timeout);
                REQUIRE((frame && *frame));
                CHECK((*frame)->data.size() == 32);
                CHECK((*frame)->data[0] == 255);
                CHECK((*frame)->data[3] == 255); // opaque
                auto sent = (*surface)->input({1, 0, cs::input::Key{"a", "KeyA", true, {}}});
                CHECK(sent);
            }
            CHECK(key_event == cs::Bytes{4, 1, 0, 0, 0, 0, 0, 'a'});
        }
    }
}

TEST_CASE("RFB failures") {
    struct Case {
        const char* name;
        cs::Bytes server_says;
        loa::Errc code;
    };
    const Case cases[] = {
        {"bad banner", {'H', 'T', 'T', 'P', '/', '1', '.', '1', ' ', '2', '0', '0'}, loa::Errc::protocol},
        {"refused", {'R', 'F', 'B', ' ', '0', '0', '3', '.', '0', '0', '8', '\n', 0, 0, 0, 0, 2, 'n', 'o'}, loa::Errc::rejected},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            FakeServer server([&](tcp::socket& s) {
                put(s, c.server_says);
                take(s, 12);
            });
            loa::runtime::Executor exec(1);
            auto surface = vnc::RfbSurface::connect(exec, test::uri("vm", "x"), {"x", server.address()}, {}, {});
            REQUIRE(!surface);
            CHECK(surface.error().code == c.code);
        }
    }
}

TEST_CASE("RFB version banners") {
    struct Case {
        const char* banner;
        std::optional<std::uint32_t> version;
    };
    for (const auto& c : {Case{"RFB 003.003\n", 3}, Case{"RFB 003.007\n", 7}, Case{"RFB 003.889\n", 8}, Case{"RFB 004.000\n", {}}, Case{"RFB 003.002\n", {}}}) {
        CAPTURE(c.banner);
        const auto got = vnc::parse_version({reinterpret_cast<const std::uint8_t*>(c.banner), 12});
        CHECK((got ? std::optional(*got) : std::nullopt) == c.version);
    }
}

TEST_CASE("X11 keysyms of DOM keys") {
    struct Case {
        const char* key;
        const char* code;
        std::optional<std::uint32_t> sym;
    };
    for (const auto& c : {Case{"a", "KeyA", 'a'}, Case{"Enter", "Enter", 0xff0d}, Case{"Enter", "NumpadEnter", 0xff8d}, Case{"7", "Numpad7", 0xffb7},
                          Case{"Shift", "ShiftRight", 0xffe2}, Case{"F12", "F12", 0xffc9}, Case{"é", "", 0xe9}, Case{"€", "", 0x10020ac},
                          Case{"Unidentified", "", {}}}) {
        CAPTURE(c.key);
        CHECK(vnc::keysym(c.key, c.code) == c.sym);
    }
}
