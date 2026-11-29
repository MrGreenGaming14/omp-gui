// ssh config aliases and `ssh -G` resolution, ProxyJump chains, path limits and known_hosts.

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/param_build.h>
#include <openssl/sha.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <ranges>

#include "internal.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/runtime/text_utf8.hpp"
#include "loa/runtime/time.hpp"

namespace loa::remote {

namespace detail {

std::optional<std::string> b64_decode(std::string_view text) {
    if (text.size() % 4 != 0) return std::nullopt;
    std::string out(text.size() / 4 * 3, '\0');
    const int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(text.data()),
                                  static_cast<int>(text.size()));
    if (n < 0) return std::nullopt;
    const auto pad = static_cast<std::size_t>(text.ends_with("==") ? 2 : text.ends_with('=') ? 1 : 0);
    out.resize(static_cast<std::size_t>(n) - pad);
    return out;
}

std::string b64_encode(std::string_view bytes) {
    std::string out((bytes.size() + 2) / 3 * 4 + 1, '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(bytes.data()),
                                  static_cast<int>(bytes.size()));
    out.resize(static_cast<std::size_t>(n));
    return out;
}

std::string lossy(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        std::size_t n = 1;
        while (n <= 4 && i + n <= s.size() && !runtime::text::valid_utf8(s.substr(i, n))) ++n;
        if (n > 4 || i + n > s.size()) {
            out += "\xEF\xBF\xBD";
            ++i;
        } else {
            out.append(s.substr(i, n));
            i += n;
        }
    }
    return out;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

} // namespace detail

using detail::lower;

namespace {

std::string_view trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

std::vector<std::string_view> words(std::string_view s) {
    std::vector<std::string_view> out;
    for (const auto r : std::views::split(s, ' ')) {
        auto w = trim(std::string_view(r.begin(), r.end()));
        while (w.starts_with('"')) w.remove_prefix(1);
        while (w.ends_with('"')) w.remove_suffix(1);
        if (!w.empty()) out.push_back(w);
    }
    return out;
}

// `*`/`?` expanded in every component, sorted; only existing regular files.
std::vector<fs::path> glob(const fs::path& pattern) {
    std::vector<fs::path> current{fs::path()};
    for (const auto& component : pattern) {
        const auto part = component.string();
        std::vector<fs::path> next;
        for (const auto& dir : current) {
            if (part.find_first_of("*?") == std::string::npos) {
                next.push_back(dir / component);
                continue;
            }
            std::vector<std::string> names;
            std::error_code ec;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                auto name = it->path().filename().string();
                if (!name.starts_with('.') && wildcard_match(part, name)) names.push_back(std::move(name));
            }
            std::ranges::sort(names);
            for (const auto& n : names) next.push_back(dir / n);
        }
        current = std::move(next);
    }
    std::erase_if(current, [](const fs::path& p) {
        std::error_code ec;
        return !fs::is_regular_file(p, ec);
    });
    return current;
}

void scan(const fs::path& file, const fs::path& base, std::size_t depth, std::vector<std::string>& out) {
    std::ifstream in(file, std::ios::binary);
    for (std::string raw; std::getline(in, raw);) {
        std::ranges::replace(raw, '\t', ' ');
        const auto line = trim(raw);
        if (line.empty() || line.starts_with('#')) continue;
        const auto cut = std::min(line.find_first_of(" ="), line.size());
        const auto key = lower(line.substr(0, cut));
        auto rest = line.substr(cut);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '=')) rest.remove_prefix(1);
        for (const auto w : words(rest)) {
            if (key == "host" && !w.starts_with('!') && w.find_first_of("*?") == std::string_view::npos && !std::ranges::contains(out, lower(w)))
                out.push_back(lower(w));
            if (key == "include" && depth < 16) {
                const auto path = w.starts_with("~/") ? runtime::fs::home().value_or(fs::path()) / w.substr(2) : base / w;
                for (const auto& p : glob(path)) scan(p, base, depth + 1, out);
            }
        }
    }
}

ResolvedHost parse_g(std::string_view text) {
    ResolvedHost out;
    for (const auto part : std::views::split(text, '\n')) {
        const auto line = trim(std::string_view(part.begin(), part.end()));
        const auto sp = line.find(' ');
        if (sp == std::string_view::npos) continue;
        const auto key = line.substr(0, sp), value = line.substr(sp + 1);
        const auto set = lower(value) == "none" ? std::nullopt : std::optional<std::string>(value);
        if (key == "hostname") out.hostname = value;
        else if (key == "user") out.user = value;
        else if (key == "port") {
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), out.port);
            if (ec != std::errc() || end != value.data() + value.size()) out.port = 0;
        } else if (key == "proxyjump") out.proxy_jump = set;
        else if (key == "identityagent") out.identity_agent = set;
    }
    return out;
}

// `[ssh://][user@]host[:port]`, IPv6 hosts in brackets.
Result<std::tuple<std::string, std::optional<std::string>, std::optional<std::uint16_t>>> parse_jump(std::string_view spec) {
    const auto bad = [&](std::string_view what) { return fail(Errc::invalid_argument, "ProxyJump `" + std::string(spec) + "`: " + std::string(what)); };
    auto s = spec.starts_with("ssh://") ? spec.substr(6) : spec;
    std::optional<std::string> user;
    if (const auto at = s.rfind('@'); at != std::string_view::npos) {
        user = std::string(s.substr(0, at));
        s = s.substr(at + 1);
    }
    std::string_view host = s;
    std::optional<std::string_view> port;
    if (s.starts_with('[')) {
        const auto close = s.find(']');
        if (close == std::string_view::npos) return bad("missing `]`");
        host = s.substr(1, close - 1);
        if (close + 1 < s.size() && s[close + 1] != ':') return bad("junk after `]`");
        if (close + 1 < s.size()) port = s.substr(close + 2);
    } else if (const auto colon = s.find(':'); colon != std::string_view::npos && s.find(':', colon + 1) == std::string_view::npos) {
        host = s.substr(0, colon);
        port = s.substr(colon + 1);
    }
    if (host.empty()) return bad("empty host");
    std::optional<std::uint16_t> number;
    if (port) {
        auto digits = port->starts_with('+') ? port->substr(1) : *port;
        std::uint16_t value = 0;
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (digits.empty() || ec != std::errc{} || end != digits.data() + digits.size() || value == 0) return bad("bad port");
        number = value;
    }
    return std::tuple{std::string(host), std::move(user), number};
}

// The hop for `alias` as resolved: `IdentityAgent` mapped to a socket (`~/` expanded).
Endpoint endpoint(std::string_view alias, ResolvedHost r) {
    std::optional<fs::path> agent;
    if (const auto& v = r.identity_agent; v && *v != "SSH_AUTH_SOCK" && *v != "$SSH_AUTH_SOCK") {
        bool home = v->starts_with("~/");
#if defined(_WIN32)
        home = home || v->starts_with("~\\");
#endif
        agent = lower(*v) == "none" ? fs::path() : home ? runtime::fs::home().value_or(fs::path()) / v->substr(2) : fs::path(*v);
    }
    return Endpoint{std::string(alias), std::move(r.hostname), r.port, std::move(r.user), std::move(agent)};
}

std::unexpected<Error> too_deep(const std::string& host) {
    return fail(Errc::invalid_argument, "ProxyJump chain for `" + host + "` is deeper than " + std::to_string(MAX_JUMPS) + " hops");
}

using Chain = std::pair<Endpoint, std::vector<Endpoint>>;

// Resolves `host` and its ProxyJump list: the first jump recursively, the others as given.
Result<Chain> chain(const Resolver& resolve, const std::string& host, std::optional<std::string_view> user, std::optional<std::uint16_t> port,
                    std::optional<std::string> list, std::vector<std::string>& stack) {
    const auto key = lower(host);
    if (std::ranges::contains(stack, key)) return fail(Errc::invalid_argument, "ProxyJump chain for `" + stack.front() + "` loops back on itself");
    if (stack.size() > MAX_JUMPS) return too_deep(stack.front());
    auto resolved = resolve(host, user, port);
    if (!resolved) return std::unexpected(resolved.error());
    if (!list) list = resolved->proxy_jump;
    if (list && lower(*list) == "none") list.reset();
    std::vector<std::string_view> specs;
    if (list) {
        for (const auto r : std::views::split(std::string_view(*list), ',')) specs.emplace_back(r.begin(), r.end());
    }
    std::vector<Endpoint> jumps;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        auto parsed = parse_jump(trim(specs[i]));
        if (!parsed) return fail(Errc::invalid_argument, "resolving " + host + ": " + parsed.error().msg);
        auto& [h, u, p] = *parsed;
        const auto uv = u ? std::optional<std::string_view>(*u) : std::nullopt;
        if (i == 0) {
            stack.push_back(key);
            auto first = chain(resolve, h, uv, p, std::nullopt, stack);
            if (!first) return std::unexpected(first.error());
            stack.pop_back();
            jumps = std::move(first->second);
            jumps.push_back(std::move(first->first));
        } else {
            auto r = resolve(h, uv, p);
            if (!r) return std::unexpected(r.error());
            jumps.push_back(endpoint(h, std::move(*r)));
        }
    }
    if (jumps.size() > MAX_JUMPS) return too_deep(host);
    return Chain{endpoint(host, std::move(*resolved)), std::move(jumps)};
}

} // namespace

std::vector<std::string> ssh_aliases(const fs::path& config) {
    std::vector<std::string> out;
    scan(config, config.has_parent_path() ? config.parent_path() : fs::path("."), 0, out);
    return out;
}

bool wildcard_match(std::string_view p, std::string_view t) noexcept {
    std::size_t pi = 0, ti = 0, sp = std::string_view::npos, st = 0;
    while (ti < t.size()) {
        if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti])) {
            ++pi, ++ti;
        } else if (pi < p.size() && p[pi] == '*') {
            sp = pi++;
            st = ti;
        } else if (sp != std::string_view::npos) {
            pi = sp + 1;
            ti = ++st;
        } else {
            return false;
        }
    }
    return std::all_of(p.begin() + static_cast<std::ptrdiff_t>(pi), p.end(), [](char c) { return c == '*'; });
}

Resolver openssh_resolver(fs::path config, fs::path program) {
    return [config = std::move(config), program = std::move(program)](std::string_view host, std::optional<std::string_view> user,
                                                                         std::optional<std::uint16_t> port) -> Result<ResolvedHost> {
        std::error_code ec;
        runtime::ProcSpec spec{.program = program, .args = {"-G", "-F", fs::is_regular_file(config, ec) ? config.string() : "none"}};
        if (user) spec.args.insert(spec.args.end(), {"-l", std::string(*user)});
        if (port) spec.args.insert(spec.args.end(), {"-p", std::to_string(*port)});
        spec.args.insert(spec.args.end(), {"--", std::string(host)});
        auto out = runtime::run(spec, {}, std::chrono::seconds(10));
        const auto what = "resolving " + std::string(host) + ": ";
        if (!out && out.error().code == Errc::not_found) return fail(Errc::not_found, what + "no OpenSSH client found; install OpenSSH to use Remote hosts");
        if (!out) return fail(out.error().code, what + out.error().msg);
        if (!out->status.ok()) return fail(Errc::io, what + "ssh -G: " + std::string(trim(out->err)));
        auto resolved = parse_g(out->out);
        if (resolved.hostname.empty() || resolved.port == 0) return fail(Errc::io, what + "ssh -G printed no hostname or port");
        return resolved;
    };
}

Result<std::string> normalize(std::string_view path) {
    if (path.find('\0') != std::string_view::npos) return fail(Errc::invalid_argument, "path contains a NUL byte");
    if (!path.starts_with('/')) return fail(Errc::invalid_argument, "path `" + std::string(path) + "` is not absolute");
    std::vector<std::string_view> parts;
    for (const auto r : std::views::split(path, '/')) {
        const std::string_view part(r.begin(), r.end());
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
    }
    std::string out;
    for (const auto p : parts) out += "/" + std::string(p);
    return out.empty() ? std::string("/") : out;
}

bool within(std::string_view path, std::string_view prefix) noexcept {
    if (prefix == "/") return true;
    return path.starts_with(prefix) && (path.size() == prefix.size() || path[prefix.size()] == '/');
}

Result<Host> resolve_host(std::string_view name, const RemoteHost& entry, const Resolver& resolver) {
    std::vector<std::string> stack;
    const auto user = entry.user ? std::optional<std::string_view>(*entry.user) : std::nullopt;
    auto c = chain(resolver, entry.host, user, entry.port, entry.proxy_jump, stack);
    if (!c) return std::unexpected(c.error());
    HostLimits l{.allowed_paths = entry.allowed_paths, .read_only = entry.read_only, .commands = entry.commands,
                 .auto_approve_writes = entry.auto_approve, .auto_approve_commands = entry.auto_approve};
    return Host{std::string(name), std::move(c->first), std::move(c->second), std::move(l)};
}

RemoteHost entry_for_alias(std::string_view alias) {
    RemoteHost e;
    e.host = alias;
    e.read_only = true;
    e.commands = e.auto_approve = false;
    return e;
}

// ---- known_hosts ----

namespace {

constexpr std::string_view CERT_SUFFIX = "-cert-v01@openssh.com";

// SSH wire reader (RFC 4251 `uint32`, `uint64`, `string`); `ok` turns false past the end.
struct Wire {
    std::string_view in;
    bool ok = true;
    std::string_view take(std::size_t n) {
        ok = ok && in.size() >= n;
        if (!ok) return {};
        const auto out = in.substr(0, n);
        in.remove_prefix(n);
        return out;
    }
    std::uint64_t num(std::size_t n) {
        std::uint64_t v = 0;
        for (const char c : take(n)) v = (v << 8) | static_cast<std::uint8_t>(c);
        return v;
    }
    std::string_view str() { return take(static_cast<std::size_t>(num(4))); }
};

std::string put_string(std::string_view s) {
    std::string out;
    for (int i = 3; i >= 0; --i) out.push_back(static_cast<char>((s.size() >> (8 * i)) & 0xff));
    return out.append(s);
}

struct Cert {
    PublicKey key; // the certified plain key
    std::uint64_t cert_type = 0, valid_after = 0, valid_before = 0;
    std::vector<std::string> principals;
    std::string ca, signed_data, signature;
};

int key_fields(std::string_view type) {
    if (type == "ssh-ed25519") return 1;
    if (type == "ssh-rsa" || type.starts_with("ecdsa-sha2-") || type == "sk-ssh-ed25519@openssh.com") return 2;
    if (type == "sk-ecdsa-sha2-nistp256@openssh.com") return 3;
    return type == "ssh-dss" ? 4 : 0;
}

std::optional<Cert> parse_cert(std::string_view blob) {
    Wire r{blob};
    const auto type = r.str();
    if (!r.ok || !type.ends_with(CERT_SUFFIX)) return std::nullopt;
    Cert c;
    c.key.type = std::string(type.substr(0, type.size() - CERT_SUFFIX.size()));
    const int fields = key_fields(c.key.type);
    (void)r.str(); // nonce
    const auto start = r.in;
    for (int i = 0; i < fields; ++i) (void)r.str();
    c.key.blob = put_string(c.key.type) + std::string(start.substr(0, start.size() - r.in.size()));
    // serial, type, key id, principals, validity, critical options, extensions, reserved, CA key
    (void)r.num(8);
    c.cert_type = r.num(4);
    (void)r.str();
    Wire principals{r.str()};
    c.valid_after = r.num(8);
    c.valid_before = r.num(8);
    for (int i = 0; i < 3; ++i) (void)r.str();
    c.ca = std::string(r.str());
    c.signed_data = std::string(blob.substr(0, blob.size() - r.in.size()));
    c.signature = std::string(r.str());
    while (principals.ok && !principals.in.empty()) c.principals.emplace_back(principals.str());
    if (!r.ok || !r.in.empty() || fields == 0 || !principals.ok) return std::nullopt;
    return c;
}

template <typename T, auto F> struct Free {
    void operator()(T* p) const { F(p); }
};
template <typename T, auto F> using Owned = std::unique_ptr<T, Free<T, F>>;

BIGNUM* bn(std::string_view v) { return BN_bin2bn(reinterpret_cast<const unsigned char*>(v.data()), static_cast<int>(v.size()), nullptr); }

// An RSA or EC public key from OpenSSL parameters.
EVP_PKEY* from_params(const char* name, OSSL_PARAM_BLD* bld) {
    Owned<OSSL_PARAM, OSSL_PARAM_free> params(OSSL_PARAM_BLD_to_param(bld));
    Owned<EVP_PKEY_CTX, EVP_PKEY_CTX_free> ctx(EVP_PKEY_CTX_new_from_name(nullptr, name, nullptr));
    EVP_PKEY* made = nullptr;
    if (params && ctx && EVP_PKEY_fromdata_init(ctx.get()) == 1) EVP_PKEY_fromdata(ctx.get(), &made, EVP_PKEY_PUBLIC_KEY, params.get());
    return made;
}

// Verifies an SSH signature blob (`string alg, string sig`) over `data` with the key `key_blob`.
bool verify(std::string_view key_blob, std::string_view data, std::string_view signature) {
    Wire s{signature}, k{key_blob};
    const auto alg = s.str(), sig = s.str(), type = k.str(), a = k.str(), b = k.str();
    const bool ed = type == "ssh-ed25519";
    if (!s.ok || (!k.ok && !ed)) return false;
    Owned<EVP_PKEY, EVP_PKEY_free> key;
    Owned<OSSL_PARAM_BLD, OSSL_PARAM_BLD_free> bld(OSSL_PARAM_BLD_new());
    const EVP_MD* md = nullptr;
    std::string der(sig);
    if (ed && alg == type && a.size() == 32) {
        key.reset(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char*>(a.data()), 32));
    } else if (type == "ssh-rsa") {
        md = alg == "rsa-sha2-256" ? EVP_sha256() : alg == "rsa-sha2-512" ? EVP_sha512() : alg == "ssh-rsa" ? EVP_sha1() : nullptr;
        Owned<BIGNUM, BN_free> e(bn(a)), n(bn(b));
        OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_N, n.get());
        OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_E, e.get());
        if (md) key.reset(from_params("RSA", bld.get()));
    } else if (type.starts_with("ecdsa-sha2-") && alg == type) {
        const char* group = a == "nistp256" ? "prime256v1" : a == "nistp384" ? "secp384r1" : a == "nistp521" ? "secp521r1" : nullptr;
        md = a == "nistp256" ? EVP_sha256() : a == "nistp384" ? EVP_sha384() : EVP_sha512();
        Wire rs{sig};
        ECDSA_SIG* es = ECDSA_SIG_new();
        BIGNUM* r_part = bn(rs.str());
        ECDSA_SIG_set0(es, r_part, bn(rs.str()));
        unsigned char* out = nullptr;
        const int len = i2d_ECDSA_SIG(es, &out);
        ECDSA_SIG_free(es);
        der = len > 0 ? std::string(reinterpret_cast<const char*>(out), static_cast<std::size_t>(len)) : "";
        OPENSSL_free(out);
        if (group && rs.ok) {
            OSSL_PARAM_BLD_push_utf8_string(bld.get(), OSSL_PKEY_PARAM_GROUP_NAME, group, 0);
            OSSL_PARAM_BLD_push_octet_string(bld.get(), OSSL_PKEY_PARAM_PUB_KEY, b.data(), b.size());
            key.reset(from_params("EC", bld.get()));
        }
    }
    Owned<EVP_MD_CTX, EVP_MD_CTX_free> ctx(EVP_MD_CTX_new());
    if (!key || !ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, md, nullptr, key.get()) != 1) return false;
    return EVP_DigestVerify(ctx.get(), reinterpret_cast<const unsigned char*>(der.data()), der.size(),
                            reinterpret_cast<const unsigned char*>(data.data()), data.size()) == 1;
}

bool hashed_matches(std::string_view hashed, const std::string& name) {
    const auto bar = hashed.find('|');
    if (bar == std::string_view::npos) return false;
    const auto salt = detail::b64_decode(hashed.substr(0, bar)), hash = detail::b64_decode(hashed.substr(bar + 1));
    if (!salt || !hash) return false;
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    HMAC(EVP_sha1(), salt->data(), static_cast<int>(salt->size()), reinterpret_cast<const unsigned char*>(name.data()), name.size(), mac, &len);
    return hash->size() == len && CRYPTO_memcmp(hash->data(), mac, len) == 0;
}

enum class Marker { none, cert_authority, revoked };

struct Entry {
    Marker marker = Marker::none;
    std::string hosts;
    PublicKey key;
    KnownKey known;

    [[nodiscard]] bool matches(const std::string& name) const {
        if (hosts.starts_with("|1|")) return hashed_matches(std::string_view(hosts).substr(3), name);
        bool matched = false;
        for (const auto part : std::views::split(hosts, ',')) {
            std::string_view pattern(part.begin(), part.end());
            const bool negated = pattern.starts_with('!');
            if (!wildcard_match(lower(negated ? pattern.substr(1) : pattern), name)) continue;
            if (negated) return false;
            matched = true;
        }
        return matched;
    }
};

const Entry* find(const std::vector<Entry>& entries, Marker marker, const PublicKey& key) {
    const auto it = std::ranges::find_if(entries, [&](const Entry& e) { return e.marker == marker && e.key.key_data() == key; });
    return it == entries.end() ? nullptr : &*it;
}

HostKeyStatus check_key(const std::vector<Entry>& entries, const PublicKey& key) {
    if (const auto* e = find(entries, Marker::revoked, key)) return {HostKeyStatus::Kind::revoked, e->known, {}};
    if (find(entries, Marker::none, key)) return {HostKeyStatus::Kind::trusted, {}, {}};
    HostKeyStatus status;
    for (const auto& e : entries) {
        if (e.marker == Marker::none) status.previous.push_back(e.known);
    }
    if (!status.previous.empty()) status.kind = HostKeyStatus::Kind::changed;
    return status;
}

} // namespace

std::optional<PublicKey> PublicKey::from_blob(std::string blob) {
    Wire r{blob};
    const auto type = r.str();
    if (!r.ok || type.empty()) return std::nullopt;
    return PublicKey{std::string(type), std::move(blob)};
}

std::optional<PublicKey> PublicKey::from_openssh(std::string_view line) {
    std::string text(line);
    std::ranges::replace(text, '\t', ' ');
    const auto w = words(text);
    auto blob = w.size() >= 2 ? detail::b64_decode(w[1]) : std::nullopt;
    auto key = blob ? from_blob(std::move(*blob)) : std::nullopt;
    if (!key || key->type != w[0]) return std::nullopt;
    return key;
}

bool PublicKey::is_certificate() const noexcept { return type.ends_with(CERT_SUFFIX); }
std::string PublicKey::to_openssh() const { return type + " " + detail::b64_encode(blob); }
std::string PublicKey::algorithm() const { return is_certificate() ? type.substr(0, type.size() - CERT_SUFFIX.size()) : type; }

PublicKey PublicKey::key_data() const {
    const auto cert = is_certificate() ? parse_cert(blob) : std::nullopt;
    return cert ? cert->key : *this;
}

std::string host_name(std::string_view hostname, std::uint16_t port) {
    if (port == 22) return std::string(hostname);
    return "[" + std::string(hostname) + "]:" + std::to_string(port);
}

std::string fingerprint(const PublicKey& key) {
    const auto plain = key.key_data();
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(plain.blob.data()), plain.blob.size(), digest);
    auto b64 = detail::b64_encode(std::string_view(reinterpret_cast<const char*>(digest), sizeof digest));
    while (b64.ends_with('=')) b64.pop_back();
    return "SHA256:" + b64;
}

Result<HostKeyStatus> KnownHosts::check(std::string_view hostname, std::uint16_t port, const PublicKey& presented) const {
    const auto name = lower(host_name(hostname, port));
    std::vector<Entry> entries;
    for (const auto& path : files_) {
        std::error_code ec;
        std::ifstream in(path, std::ios::binary);
        if (!in && fs::exists(path, ec)) return fail(Errc::io, "reading " + path.string());
        std::size_t index = 0;
        for (std::string raw; std::getline(in, raw);) {
            ++index;
            std::ranges::replace(raw, '\t', ' ');
            auto w = words(raw);
            if (w.empty() || w[0].starts_with('#')) continue;
            const auto marker = w[0] == "@revoked" ? Marker::revoked : w[0] == "@cert-authority" ? Marker::cert_authority : Marker::none;
            if (marker == Marker::none && w[0].starts_with('@')) continue;
            if (marker != Marker::none) w.erase(w.begin());
            auto key = w.size() >= 3 ? PublicKey::from_openssh(std::string(w[1]) + " " + std::string(w[2])) : std::nullopt;
            if (!key) continue;
            Entry e{marker, std::string(w[0]), *key, KnownKey{path, index, key->algorithm(), fingerprint(*key)}};
            if (e.matches(name)) entries.push_back(std::move(e));
        }
    }
    if (!presented.is_certificate()) return check_key(entries, presented);
    const auto cert = parse_cert(presented.blob);
    if (const auto ca = cert ? PublicKey::from_blob(cert->ca) : std::nullopt) {
        if (const auto* e = find(entries, Marker::revoked, *ca)) return HostKeyStatus{HostKeyStatus::Kind::revoked, e->known, {}};
        const auto now = runtime::time::now_secs();
        const bool principal = cert->principals.empty() || std::ranges::contains(cert->principals, std::string(hostname));
        if (find(entries, Marker::cert_authority, *ca) && cert->cert_type == 2 && principal && verify(cert->ca, cert->signed_data, cert->signature) &&
            cert->valid_after <= now && now < cert->valid_before)
            return HostKeyStatus{HostKeyStatus::Kind::trusted, {}, {}};
    }
    // Not vouched for by a CA on file: judge the certified key itself.
    return check_key(entries, presented.key_data());
}

Result<> KnownHosts::add(std::string_view hostname, std::uint16_t port, const PublicKey& key) const {
    std::lock_guard guard(write_lock_);
    std::error_code ec;
    if (write_to_.has_parent_path()) fs::create_directories(write_to_.parent_path(), ec);
    bool newline = false;
    if (std::ifstream in(write_to_, std::ios::binary | std::ios::ate); in && in.tellg() > 0) {
        in.seekg(-1, std::ios::end);
        newline = in.get() != '\n';
    }
    std::ofstream out(write_to_, std::ios::binary | std::ios::app);
    if (!out || !(out << (newline ? "\n" : "") << host_name(hostname, port) << " " << key.key_data().to_openssh() << "\n") || !out.flush())
        return fail(Errc::io, "known_hosts " + write_to_.string() + ": cannot append");
    return {};
}

} // namespace loa::remote
