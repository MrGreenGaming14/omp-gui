// Discovery: address resolution, the tailnet scan and mDNS (DNS-SD `_loa._udp.local.`) announce and browse.

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <mdns.h>
#include <net/if.h>
#include <poll.h>

#include <asio/ip/tcp.hpp>
#include <cctype>
#include <charconv>
#include <cstring>
#include <deque>
#include <format>
#include <stop_token>

#include "loa/runtime/json.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/runtime/time.hpp"
#include "loa/runtime/util.hpp"
#include "quic.hpp"

namespace loa::p2p {
namespace {

namespace json = loa::runtime::json;

NearbyPeer nearby(NodeId key, NearbySource source, std::optional<std::string> name, std::vector<SocketAddr> addresses) {
    return NearbyPeer{key, std::move(name), std::move(addresses), source, runtime::time::now_ms(), {}, {}};
}

std::string lowered(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::optional<std::string> dns_name(std::string_view raw) {
    std::string_view name = raw.ends_with('.') ? raw.substr(0, raw.size() - 1) : raw;
    auto label_ok = [](std::string_view l) {
        return !l.empty() && l.size() <= 63 && !l.starts_with('-') && !l.ends_with('-') &&
               std::ranges::all_of(l, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; });
    };
    if (name.size() > 253 || name.find('.') == std::string_view::npos) return std::nullopt;
    for (std::size_t start = 0;;) {
        const auto dot = name.find('.', start);
        if (!label_ok(name.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start)))
            return std::nullopt;
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return lowered(std::string(name));
}

// The distinct addresses `host` resolves to, with `port`.
Result<std::vector<SocketAddr>> lookup_host(const std::string& host, std::uint16_t port) {
    asio::io_context io;
    std::error_code ec;
    const auto found = asio::ip::tcp::resolver(io).resolve(host, std::to_string(port), asio::ip::tcp::resolver::flags{}, ec);
    if (ec) return fail(Errc::io, ec.message());
    std::vector<SocketAddr> out;
    for (const auto& entry : found) {
        auto text = quic::endpoint_text(quic::Endpoint(entry.endpoint().address(), port));
        if (std::ranges::find(out, text) == out.end()) out.push_back(std::move(text));
    }
    return out;
}

} // namespace

Result<std::vector<std::string>> parse_tailscale_status(std::string_view text) {
    auto root = json::parse(text);
    if (!root) return fail(Errc::io, "invalid tailscale status: " + root.error().msg);
    const auto* peer_value = root->find("Peer");
    const auto* peers = peer_value ? peer_value->as_object() : nullptr;
    if (!peers) return fail(Errc::io, "tailscale status has no Peer object");
    std::vector<std::string> names;
    for (const auto& [_, peer] : *peers) {
        const auto* online = peer.find("Online");
        if (online && online->as_bool() && !*online->as_bool()) continue;
        const auto* dns = peer.find("DNSName");
        if (!dns || !dns->as_string()) continue;
        if (auto name = dns_name(*dns->as_string())) names.push_back(std::move(*name));
    }
    std::ranges::sort(names);
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

Result<std::vector<NearbyPeer>> scan_tailnet(const std::filesystem::path& executable, std::uint16_t port,
                                             const NodeProbe& probe) {
    auto output = runtime::run(runtime::ProcSpec{.program = executable, .args = {"status", "--json"}}, {},
                               std::chrono::seconds(10));
    if (!output) return std::unexpected(output.error());
    if (!output->status.ok())
        return fail(Errc::io, std::format("tailscale status exited with {}: {}", output->status.to_string(),
                                          runtime::text::trim(output->err)));
    auto names = parse_tailscale_status(output->out);
    if (!names) return std::unexpected(names.error());
    std::vector<NearbyPeer> found;
    for (const auto& name : *names)
        for (const auto& address : lookup_host(name, port).value_or(std::vector<SocketAddr>{}))
            if (auto key = probe(address)) {
                found.push_back(nearby(*key, NearbySource::tailscale, name.substr(0, name.find('.')), {address}));
                break;
            }
    return found;
}

std::uint16_t port_of(std::string_view addr) {
    const auto colon = addr.rfind(':');
    std::uint16_t port = 0;
    if (colon == std::string_view::npos ||
        std::from_chars(addr.data() + colon + 1, addr.data() + addr.size(), port).ptr != addr.data() + addr.size())
        return 0;
    return port;
}

Result<std::vector<SocketAddr>> resolve(std::string_view address, std::uint16_t default_port) {
    std::string host(address);
    std::uint16_t port = default_port;
    if (const auto p = port_of(address); p != 0 || address.ends_with(":0")) {
        port = p;
        host = std::string(address.substr(0, address.rfind(':')));
    }
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    auto out = lookup_host(host, port);
    if (out && out->empty()) out = fail(Errc::io, "no addresses");
    if (!out) return fail(Errc::invalid_argument, std::format("invalid address \"{}\": {}", address, out.error().msg));
    return out;
}

namespace {

constexpr std::string_view KEY = "node", TCP = "tcp", NAME = "name";
constexpr std::size_t LABEL_KEY_CHARS = 16;
constexpr std::uint32_t TTL = 120;
constexpr auto BROWSE_EVERY = std::chrono::seconds(10);
constexpr int POLL_MS = 200;
constexpr std::size_t BUFFER_WORDS = 2048; // 8 KiB, 32-bit aligned as mdns.h requires

const std::string* property(const ServiceRecord& record, std::string_view key) {
    for (const auto& [k, v] : record.txt)
        if (k == key) return &v;
    return nullptr;
}

mdns_string_t view(const std::string& text) { return {text.data(), text.size()}; }

void local_addresses(std::vector<sockaddr_in>& v4, std::vector<sockaddr_in6>& v6) {
    v4.clear();
    v6.clear();
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || !(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
        if (it->ifa_addr->sa_family == AF_INET) {
            sockaddr_in addr;
            std::memcpy(&addr, it->ifa_addr, sizeof addr);
            if (addr.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) v4.push_back(addr);
        } else if (it->ifa_addr->sa_family == AF_INET6) {
            sockaddr_in6 addr;
            std::memcpy(&addr, it->ifa_addr, sizeof addr);
            if (!IN6_IS_ADDR_LOOPBACK(&addr.sin6_addr) && !IN6_IS_ADDR_V4MAPPED(&addr.sin6_addr)) v6.push_back(addr);
        }
    }
    freeifaddrs(list);
}

struct Heard {
    std::optional<std::uint16_t> port;
    std::string target;
    std::optional<std::vector<std::pair<std::string, std::string>>> txt;
};

} // namespace

std::optional<NearbyPeer> parse_service(const ServiceRecord& service) {
    const auto port = service.port;
    if (service.ty_domain != MDNS_SERVICE_TYPE || port == 0) return std::nullopt;
    const auto* key = property(service, KEY);
    auto node = key ? NodeId::parse(*key) : Result<NodeId>(fail(Errc::invalid_argument, ""));
    if (!node) return std::nullopt;
    auto tcp = port;
    if (const auto* text = property(service, TCP)) {
        const auto [end, ec] = std::from_chars(text->data(), text->data() + text->size(), tcp);
        if (ec != std::errc{} || end != text->data() + text->size() || tcp == 0) return std::nullopt;
    }
    std::vector<asio::ip::address> ips;
    for (const auto& text : service.addresses) {
        std::error_code ec;
        if (auto ip = asio::ip::make_address(text, ec); !ec) ips.push_back(ip);
    }
    std::ranges::sort(ips);
    std::vector<SocketAddr> addresses;
    for (const auto& ip : ips) addresses.push_back(quic::endpoint_text({ip, port}));
    if (tcp != port)
        for (const auto& ip : ips) addresses.push_back(quic::endpoint_text({ip, tcp}));
    std::optional<std::string> name;
    if (const auto* text = property(service, NAME); text && !text->empty()) name = *text;
    return nearby(*node, NearbySource::mdns, std::move(name), std::move(addresses));
}

namespace {

class MdnsService final : public Mdns {
  public:
    ServiceRecord own;
    NodeId own_node;
    std::vector<int> sockets;
    std::vector<sockaddr_in> local_v4;
    std::vector<sockaddr_in6> local_v6;
    std::map<std::string, Heard> heard;                    // fullname (lowered) -> what's known
    std::map<std::string, std::set<std::string>> host_ips; // hostname (lowered) -> IPs
    std::map<std::string, NearbyPeer> sent;                // fullname -> last pushed
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<NearbyPeer> queue;
    bool done = false;
    std::jthread thread;

    ~MdnsService() override {
        thread = {}; // request_stop + join
        each_socket(0, [](int sock, void* buf, std::size_t size, mdns_record_t answer, mdns_record_t* extra, std::size_t n) {
            mdns_goodbye_multicast(sock, buf, size, answer, nullptr, 0, extra, n);
        });
        for (int sock : sockets) mdns_socket_close(sock);
    }

    std::optional<NearbyPeer> next() override {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&] { return !queue.empty() || done; });
        if (queue.empty()) return std::nullopt;
        auto peer = std::move(queue.front());
        queue.pop_front();
        return peer;
    }

    void stop() override { thread.request_stop(); }

    // The PTR answer and its SRV, TXT, A and AAAA records with `ttl`.
    void records(std::uint32_t ttl, mdns_record_t& answer, std::vector<mdns_record_t>& extra) {
        local_addresses(local_v4, local_v6);
        const auto record = [&](const std::string& name, mdns_record_type_t type, std::uint16_t rclass) {
            mdns_record_t r{};
            r.name = view(name);
            r.type = type;
            r.rclass = rclass;
            r.ttl = ttl;
            return r;
        };
        answer = record(own.ty_domain, MDNS_RECORDTYPE_PTR, 0);
        answer.data.ptr.name = view(own.fullname);
        extra.clear();
        auto& srv = extra.emplace_back(record(own.fullname, MDNS_RECORDTYPE_SRV, MDNS_CACHE_FLUSH));
        srv.data.srv.port = own.port;
        srv.data.srv.name = view(own.hostname);
        for (const auto& [k, v] : own.txt) {
            auto& txt = extra.emplace_back(record(own.fullname, MDNS_RECORDTYPE_TXT, MDNS_CACHE_FLUSH));
            txt.data.txt.key = view(k);
            txt.data.txt.value = view(v);
        }
        for (const auto& addr : local_v4)
            extra.emplace_back(record(own.hostname, MDNS_RECORDTYPE_A, MDNS_CACHE_FLUSH)).data.a.addr = addr;
        for (const auto& addr : local_v6)
            extra.emplace_back(record(own.hostname, MDNS_RECORDTYPE_AAAA, MDNS_CACHE_FLUSH)).data.aaaa.addr = addr;
    }

    // Calls `send(sock, buffer, size, answer, extra, count)` on every socket with records of `ttl`.
    template <class Send>
    void each_socket(std::uint32_t ttl, Send send) {
        std::vector<std::uint32_t> buffer(BUFFER_WORDS);
        mdns_record_t answer;
        std::vector<mdns_record_t> extra;
        records(ttl, answer, extra);
        for (int sock : sockets) send(sock, buffer.data(), buffer.size() * 4, answer, extra.data(), extra.size());
    }

    void browse() {
        std::vector<std::uint32_t> buffer(BUFFER_WORDS);
        for (int sock : sockets)
            mdns_query_send(sock, MDNS_RECORDTYPE_PTR, own.ty_domain.data(), own.ty_domain.size(), buffer.data(),
                            buffer.size() * 4, 0);
    }

    void answer_question(int sock, const sockaddr* from, std::size_t addrlen, std::uint16_t query_id, std::uint16_t rtype,
                         std::uint16_t rclass, const std::string& name) {
        const bool any = rtype == MDNS_RECORDTYPE_ANY;
        const auto key = lowered(name); // ours are lower case
        const bool ours = (key == own.ty_domain && (any || rtype == MDNS_RECORDTYPE_PTR)) ||
                          (key == own.fullname && (any || rtype == MDNS_RECORDTYPE_SRV || rtype == MDNS_RECORDTYPE_TXT)) ||
                          (key == own.hostname && (any || rtype == MDNS_RECORDTYPE_A || rtype == MDNS_RECORDTYPE_AAAA));
        if (!ours) return;
        std::vector<std::uint32_t> buffer(BUFFER_WORDS);
        mdns_record_t answer;
        std::vector<mdns_record_t> extra;
        records(TTL, answer, extra);
        if (rclass & MDNS_UNICAST_RESPONSE)
            mdns_query_answer_unicast(sock, from, addrlen, buffer.data(), buffer.size() * 4, query_id,
                                      static_cast<mdns_record_type_t>(rtype), name.data(), name.size(), answer, nullptr, 0,
                                      extra.data(), extra.size());
        else
            mdns_query_answer_multicast(sock, buffer.data(), buffer.size() * 4, answer, nullptr, 0, extra.data(), extra.size());
    }

    void heard_record(std::uint16_t rtype, std::uint32_t ttl, const void* data, std::size_t size, const std::string& key,
                      std::size_t offset, std::size_t length) {
        char text[256];
        const bool instance = key.ends_with("." + own.ty_domain);
        if (rtype == MDNS_RECORDTYPE_PTR && key == own.ty_domain) {
            auto target = mdns_record_parse_ptr(data, size, offset, length, text, sizeof text);
            auto name = lowered(std::string(target.str, target.length));
            if (ttl != 0) heard[name];
            else heard.erase(name), sent.erase(name);
        } else if (rtype == MDNS_RECORDTYPE_SRV && instance) {
            auto srv = mdns_record_parse_srv(data, size, offset, length, text, sizeof text);
            auto& entry = heard[key];
            entry.port = srv.port;
            entry.target = lowered(std::string(srv.name.str, srv.name.length));
            update(key);
        } else if (rtype == MDNS_RECORDTYPE_TXT && instance) {
            std::array<mdns_record_txt_t, 32> pairs{};
            auto count = mdns_record_parse_txt(data, size, offset, length, pairs.data(), pairs.size());
            auto& txt = heard[key].txt.emplace();
            for (std::size_t i = 0; i < count; ++i)
                txt.emplace_back(std::string(pairs[i].key.str, pairs[i].key.length), std::string(pairs[i].value.str, pairs[i].value.length));
            update(key);
        } else if (rtype == MDNS_RECORDTYPE_A || rtype == MDNS_RECORDTYPE_AAAA) {
            sockaddr_in6 addr6{};
            sockaddr_in addr4{};
            if (rtype == MDNS_RECORDTYPE_A) mdns_record_parse_a(data, size, offset, length, &addr4);
            else mdns_record_parse_aaaa(data, size, offset, length, &addr6);
            char ip[INET6_ADDRSTRLEN] = {};
            if (rtype == MDNS_RECORDTYPE_A) inet_ntop(AF_INET, &addr4.sin_addr, ip, sizeof ip);
            else inet_ntop(AF_INET6, &addr6.sin6_addr, ip, sizeof ip);
            add_ip(key, ip, ttl);
        }
    }

    void add_ip(const std::string& host, const std::string& ip, std::uint32_t ttl) {
        if (ttl == 0) {
            if (auto it = host_ips.find(host); it != host_ips.end()) it->second.erase(ip);
            return;
        }
        if (!host_ips[host].insert(ip).second) return;
        for (const auto& [fullname, entry] : heard)
            if (entry.target == host) update(fullname);
    }

    void update(const std::string& fullname) {
        auto it = heard.find(fullname);
        if (it == heard.end() || !it->second.port || !it->second.txt) return;
        auto ips = host_ips.find(it->second.target);
        if (ips == host_ips.end() || ips->second.empty()) return;
        const ServiceRecord record{own.ty_domain, fullname, it->second.target, *it->second.port, *it->second.txt,
                                   {ips->second.begin(), ips->second.end()}};
        auto peer = parse_service(record);
        if (!peer || peer->key == own_node) return;
        if (auto last = sent.find(fullname); last != sent.end()) {
            auto same = *peer;
            same.seen_ms = last->second.seen_ms;
            if (same == last->second) return;
        }
        sent[fullname] = *peer;
        {
            std::lock_guard lock(mutex);
            queue.push_back(std::move(*peer));
        }
        ready.notify_one();
    }

    static int callback(int sock, const sockaddr* from, std::size_t addrlen, mdns_entry_type_t entry, std::uint16_t query_id,
                        std::uint16_t rtype, std::uint16_t rclass, std::uint32_t ttl, const void* data, std::size_t size,
                        std::size_t name_offset, std::size_t, std::size_t record_offset, std::size_t record_length,
                        void* user_data) {
        auto* self = static_cast<MdnsService*>(user_data);
        char text[256];
        auto offset = name_offset;
        auto extracted = mdns_string_extract(data, size, &offset, text, sizeof text);
        const std::string name(extracted.str, extracted.length);
        if (entry == MDNS_ENTRYTYPE_QUESTION) self->answer_question(sock, from, addrlen, query_id, rtype, rclass, name);
        else self->heard_record(rtype, ttl, data, size, lowered(name), record_offset, record_length);
        return 0;
    }

    void run(std::stop_token stop) {
        each_socket(TTL, [](int sock, void* buf, std::size_t size, mdns_record_t answer, mdns_record_t* extra, std::size_t n) {
            mdns_announce_multicast(sock, buf, size, answer, nullptr, 0, extra, n);
        });
        browse();
        auto next_browse = std::chrono::steady_clock::now() + BROWSE_EVERY;
        std::vector<std::uint32_t> buffer(BUFFER_WORDS);
        std::vector<pollfd> fds;
        for (int sock : sockets) fds.push_back({sock, POLLIN, 0});
        while (!stop.stop_requested()) {
            if (poll(fds.data(), fds.size(), POLL_MS) > 0)
                for (auto& fd : fds) {
                    if (fd.revents & POLLIN) mdns_socket_listen(fd.fd, buffer.data(), buffer.size() * 4, &callback, this);
                    fd.revents = 0;
                }
            if (std::chrono::steady_clock::now() >= next_browse) {
                browse();
                next_browse = std::chrono::steady_clock::now() + BROWSE_EVERY;
            }
        }
        std::lock_guard lock(mutex);
        done = true;
        ready.notify_all();
    }
};

} // namespace

Result<std::unique_ptr<Mdns>> Mdns::start(const NodeId& node, std::uint16_t udp_port, std::uint16_t tcp_port,
                                          const std::string& name) {
    if (udp_port == 0 || tcp_port == 0) return fail(Errc::io, "mDNS ports must not be zero");
    auto service = std::make_unique<MdnsService>();
    const auto key = node.to_string(), label = "loa-" + key.substr(0, LABEL_KEY_CHARS);
    auto& own = service->own;
    own = {std::string(MDNS_SERVICE_TYPE), label + "." + std::string(MDNS_SERVICE_TYPE), label + ".local.", udp_port,
           {{std::string(KEY), key}, {std::string(TCP), std::to_string(tcp_port)}}, {}};
    if (!name.empty()) own.txt.emplace_back(std::string(NAME), name);
    service->own_node = node;

    sockaddr_in v4{};
    v4.sin_family = AF_INET;
    v4.sin_addr.s_addr = INADDR_ANY;
    v4.sin_port = htons(MDNS_PORT);
    const int sock4 = mdns_socket_open_ipv4(&v4);
    const int open_error = errno;
    if (sock4 < 0)
        return fail(Errc::io, "mDNS: cannot open the IPv4 multicast socket on port 5353: " + std::string(std::strerror(open_error)));
    service->sockets.push_back(sock4);
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_addr = in6addr_any;
    v6.sin6_port = htons(MDNS_PORT);
    if (const int sock6 = mdns_socket_open_ipv6(&v6); sock6 >= 0) service->sockets.push_back(sock6);

    auto* raw = service.get();
    service->thread = std::jthread([raw](std::stop_token stop) { raw->run(std::move(stop)); });
    return std::unique_ptr<Mdns>(std::move(service));
}

} // namespace loa::p2p
