// The node itself: keys, pairing over each transport, peers persisted, mDNS records.

#include "fixture.hpp"
#include "quic.hpp" // the mDNS record and relay URL parsers are internal; their tables are the boundaries

using namespace fixture;

TEST_CASE("node keys") {
    const auto key = trust::NodeIdentity::from_secret_bytes(std::array<std::uint8_t, 32>{9}).public_key().to_string();
    struct Case {
        const char* name;
        std::string text;
        bool ok;
    };
    const Case cases[] = {{"hex", key, true},           {"padded", "  " + key + "\n", true},
                          {"biscuit form", "ed25519/" + key, true}, {"short", "abc", false},
                          {"not a point", "02" + std::string(62, '0'), false}};
    for (const auto& c : cases) {
        SUBCASE(c.name) { CHECK(Node::parse_key(c.text).has_value() == c.ok); }
    }
}

TEST_CASE("pairing over each transport") {
    struct Case {
        const char* name;
        bool tcp;
        TransportKind kind;
    };
    for (const auto& c : {Case{"direct QUIC", false, TransportKind::quic}, Case{"TCP fallback", true, TransportKind::tcp}}) {
        SUBCASE(c.name) {
            Pair pair(c.tcp);
            const auto peers = pair.guest.node->peers();
            REQUIRE(peers.size() == 1);
            CHECK(peers[0].online);
            CHECK(peers[0].name == "owner");
            CHECK(peers[0].transport == c.kind);
            CHECK(peers[0].shared_protocol == true);
            CHECK(peers[0].protocols == local_protocols());
            CHECK(pair.owner.node->peer_name(pair.guest.node->key()) == "guest");
        }
    }
    SUBCASE("relay") {
        const char* url = std::getenv("LOA_TEST_RELAY_URL");
        if (!url) {
            MESSAGE("SKIP: set LOA_TEST_RELAY_URL to an iroh relay (`iroh-relay --dev`: http://127.0.0.1:3340)");
            return;
        }
        Peer owner("owner", {}, url), guest("guest", {}, url);
        REQUIRE(guest.node->add_peer(owner.key())); // no address: only the relay reaches it
        bool relayed = false; // each probe waits up to CALL_TIMEOUT while the relay connects
        for (int i = 0; i < 10 && !relayed; ++i, std::this_thread::sleep_for(100ms)) {
            guest.node->refresh_presence();
            relayed = guest.node->peers().at(0).online && guest.node->peers()[0].transport == TransportKind::relay;
        }
        CHECK(relayed);
    }
}

TEST_CASE("peers persist and refuse bad input") {
    Peer a("alpha");
    const auto other = trust::NodeIdentity::from_secret_bytes(std::array<std::uint8_t, 32>{3}).public_key().to_string();
    REQUIRE(a.node->add_peer(other, "127.0.0.1:9"));
    REQUIRE(a.node->rename_peer(other, "Bob"));
    CHECK(a.node->add_peer(a.key()).error().code == Errc::invalid_argument);
    CHECK(a.node->add_peer(other, "no such host.invalid").error().code == Errc::invalid_argument);
    CHECK(a.node->rename_peer(a.key(), "x").error().code == Errc::not_found);
    a.node.reset();
    a.open("alpha");
    const auto peers = a.node->peers();
    REQUIRE(peers.size() == 1);
    CHECK(peers[0].name == "Bob");
    CHECK(peers[0].addresses == std::vector<SocketAddr>{"127.0.0.1:9"});
    CHECK_FALSE(peers[0].online);
    REQUIRE(a.node->remove_peer(other));
    CHECK(a.node->peers().empty());
}

TEST_CASE("mDNS records") {
    const auto key = trust::NodeIdentity::from_secret_bytes(std::array<std::uint8_t, 32>{4}).public_key();
    const ServiceRecord good{std::string(MDNS_SERVICE_TYPE), "x._loa._udp.local.", "x.local.", 31415,
                             {{"node", key.to_string()}, {"tcp", "31416"}, {"name", "box"}}, {"10.0.0.2", "fe80::1"}};
    struct Case {
        const char* name;
        std::function<void(ServiceRecord&)> change;
        std::optional<std::vector<SocketAddr>> addresses;
    };
    const Case cases[] = {
        {"udp then tcp", [](ServiceRecord&) {},
         std::vector<SocketAddr>{"10.0.0.2:31415", "[fe80::1]:31415", "10.0.0.2:31416", "[fe80::1]:31416"}},
        {"same ports", [](ServiceRecord& r) { r.txt[1].second = "31415"; }, std::vector<SocketAddr>{"10.0.0.2:31415", "[fe80::1]:31415"}},
        {"other service", [](ServiceRecord& r) { r.ty_domain = "_http._tcp.local."; }, std::nullopt},
        {"no key", [](ServiceRecord& r) { r.txt.erase(r.txt.begin()); }, std::nullopt},
        {"bad key", [](ServiceRecord& r) { r.txt[0].second = "nope"; }, std::nullopt},
        {"bad tcp port", [](ServiceRecord& r) { r.txt[1].second = "x"; }, std::nullopt},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto record = good;
            c.change(record);
            const auto peer = parse_service(record);
            REQUIRE(peer.has_value() == c.addresses.has_value());
            if (peer) {
                CHECK(peer->key == key);
                CHECK(peer->name == "box");
                CHECK(peer->addresses == *c.addresses);
            }
        }
    }
    const auto names = parse_tailscale_status(
        R"({"Peer": {"a": {"DNSName": "Box.tail.ts.net.", "Online": true}, "b": {"DNSName": "off.ts.net.", "Online": false},
                     "c": {"DNSName": "bad_name.ts.net."}}})");
    CHECK(names == std::vector<std::string>{"box.tail.ts.net"});
}

TEST_CASE("relay URLs") {
    struct Case {
        std::string_view text;
        std::optional<quic::RelayUrl> url;
    };
    const Case cases[] = {
        {"http://127.0.0.1:3340", quic::RelayUrl{false, "127.0.0.1", 3340, "/relay"}},
        {"https://relay.example", quic::RelayUrl{true, "relay.example", 443, "/relay"}},
        {"https://relay.example/base/x?y#z", quic::RelayUrl{true, "relay.example", 443, "/base/relay"}},
        {"http://[::1]:5/", quic::RelayUrl{false, "::1", 5, "/relay"}},
        {"ftp://relay.example", std::nullopt},
        {"http://", std::nullopt},
        {"relay.example", std::nullopt},
    };
    for (const auto& c : cases) {
        CAPTURE(c.text);
        const auto url = quic::RelayUrl::parse(c.text);
        REQUIRE(url.has_value() == c.url.has_value());
        if (!url) continue;
        CHECK(url->tls == c.url->tls);
        CHECK(url->host == c.url->host);
        CHECK(url->port == c.url->port);
        CHECK(url->path == c.url->path);
    }
}
