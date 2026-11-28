// Byte-exact check against `cpp/tests/golden/p2p/mdns.json`, written by `cpp/tests/format_golden_gen` from the Rust
// `mdns::Announce::info` (an mdns-sd `ServiceInfo`): the service type, instance and host names, port, and the TXT
// keys `node`/`tcp`/`name` in order. Rust's `mdns::parse` is private to its crate, so how a browse reads each record
// back is checked against its rules here: node from `node`, TCP port from `tcp`, sorted IPs, empty names dropped.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "loa/p2p/discovery.hpp"
#include "loa/runtime/json.hpp"

using namespace loa::p2p;
namespace json = loa::runtime::json;

namespace {

json::Value record_json(const ServiceRecord& r) {
    json::Array txt;
    for (const auto& [k, v] : r.txt) txt.emplace_back(json::Array{k, v});
    return json::Object{{"ty_domain", r.ty_domain},
                        {"fullname", r.fullname},
                        {"hostname", r.hostname},
                        {"port", static_cast<std::int64_t>(r.port)},
                        {"txt", std::move(txt)}};
}

const json::Value& at(const json::Value& v, std::string_view key) {
    const auto* found = v.find(key);
    REQUIRE(found);
    return *found;
}

std::string str(const json::Value& v, std::string_view key) { return *at(v, key).as_string(); }

} // namespace

TEST_CASE("format: mDNS announcements match the Rust service records") {
    std::ifstream in(std::filesystem::path(LOA_GOLDEN_DIR) / "p2p" / "mdns.json", std::ios::binary);
    REQUIRE(in);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    const auto golden = json::parse(text);
    REQUIRE(golden);
    REQUIRE(golden->as_array());
    REQUIRE(golden->as_array()->size() == 3);

    json::Array ours;
    for (const auto& c : *golden->as_array()) {
        const auto& a = at(c, "announce");
        INFO(json::dump(a));
        auto node = NodeId::parse(str(a, "node"));
        REQUIRE(node);
        const auto udp = static_cast<std::uint16_t>(*at(a, "udp_port").as_i64());
        const auto tcp = static_cast<std::uint16_t>(*at(a, "tcp_port").as_i64());
        const Announce announce{*node, udp, tcp, str(a, "name")};
        auto record = announce.info();
        REQUIRE(record);
        CHECK(record->ty_domain == MDNS_SERVICE_TYPE);
        CHECK(json::dump(record_json(*record)) == json::dump(at(c, "record")));
        ours.emplace_back(json::Object{{"announce", a}, {"record", record_json(*record)}});

        // A browse that resolved the record at these addresses.
        record->addresses = {"192.168.1.20", "fd00::7", "10.0.0.7"};
        auto peer = parse_service(*record);
        REQUIRE(peer);
        CHECK(peer->key == *node);
        CHECK(peer->source == NearbySource::mdns);
        CHECK(peer->name == (announce.name.empty() ? std::nullopt : std::optional(announce.name)));
        std::vector<SocketAddr> want;
        for (const auto port : udp == tcp ? std::vector{udp} : std::vector{udp, tcp})
            for (const char* ip : {"10.0.0.7:", "192.168.1.20:", "[fd00::7]:"}) want.push_back(ip + std::to_string(port));
        CHECK(peer->addresses == want);
    }
    // Re-encoded from the records built here, the file comes back byte for byte.
    CHECK(json::dump_pretty(json::Value(std::move(ours))) + "\n" == text);
}
