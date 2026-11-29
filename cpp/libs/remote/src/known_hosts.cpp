#include "loa/remote/known_hosts.hpp"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/param_build.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <memory>
#include <ranges>
#include <sstream>
#include <system_error>

#include "loa/runtime/ssh.hpp"
#include "loa/runtime/time.hpp"
#include "wire.hpp"

namespace loa::remote {

namespace {

constexpr std::string_view CERT_SUFFIX = "-cert-v01@openssh.com";

// The number of wire fields after the type (and, for certificates, the nonce) of a plain key.
std::optional<int> key_fields(std::string_view type) {
    if (type == "ssh-ed25519") return 1;
    if (type == "ssh-rsa" || type == "sk-ssh-ed25519@openssh.com" || type.starts_with("ecdsa-sha2-")) return 2;
    if (type == "sk-ecdsa-sha2-nistp256@openssh.com") return 3;
    if (type == "ssh-dss") return 4;
    return std::nullopt;
}

struct Cert {
    PublicKey key; // the certified plain key
    std::uint32_t cert_type = 0;
    std::vector<std::string> principals;
    std::uint64_t valid_after = 0;
    std::uint64_t valid_before = 0;
    std::string signature_key;
    std::string signed_data;
    std::string signature;
};

std::optional<Cert> parse_cert(std::string_view blob) {
    wire::Reader r(blob);
    const auto type = r.string();
    if (!type || !type->ends_with(CERT_SUFFIX)) return std::nullopt;
    Cert c;
    c.key.type = std::string(type->substr(0, type->size() - CERT_SUFFIX.size()));
    const auto fields = key_fields(c.key.type);
    if (!fields || !r.string()) return std::nullopt; // nonce
    wire::put_string(c.key.blob, c.key.type);
    const auto start = r.offset();
    for (int i = 0; i < *fields; ++i) {
        if (!r.string()) return std::nullopt;
    }
    c.key.blob.append(blob.substr(start, r.offset() - start));
    std::optional<std::uint32_t> cert_type;
    std::optional<std::uint64_t> after, before;
    std::optional<std::string_view> principals, sig_key, signature;
    // serial, type, key id, principals, validity, critical options, extensions, reserved, CA key
    if (!(r.u64() && (cert_type = r.u32()) && r.string() && (principals = r.string()) && (after = r.u64()) && (before = r.u64()) &&
          r.string() && r.string() && r.string() && (sig_key = r.string()))) {
        return std::nullopt;
    }
    c.signed_data = std::string(blob.substr(0, r.offset()));
    signature = r.string();
    if (!signature || !r.empty()) return std::nullopt;
    for (wire::Reader p(*principals); !p.empty();) {
        const auto s = p.string();
        if (!s) return std::nullopt;
        c.principals.emplace_back(*s);
    }
    c.cert_type = *cert_type;
    c.valid_after = *after;
    c.valid_before = *before;
    c.signature_key = std::string(*sig_key);
    c.signature = std::string(*signature);
    return c;
}

template <typename T, void (*F)(T*)>
struct Free {
    void operator()(T* p) const { F(p); }
};
using Pkey = std::unique_ptr<EVP_PKEY, Free<EVP_PKEY, EVP_PKEY_free>>;
using MdCtx = std::unique_ptr<EVP_MD_CTX, Free<EVP_MD_CTX, EVP_MD_CTX_free>>;
using Bn = std::unique_ptr<BIGNUM, Free<BIGNUM, BN_free>>;
using ParamBld = std::unique_ptr<OSSL_PARAM_BLD, Free<OSSL_PARAM_BLD, OSSL_PARAM_BLD_free>>;

Bn mpint(std::string_view bytes) {
    return Bn(BN_bin2bn(reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()), nullptr));
}

Pkey pkey_from_params(const char* type, OSSL_PARAM_BLD* bld) {
    OSSL_PARAM* params = OSSL_PARAM_BLD_to_param(bld);
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_from_name(nullptr, type, nullptr)) {
        if (params && EVP_PKEY_fromdata_init(ctx) == 1) EVP_PKEY_fromdata(ctx, &key, EVP_PKEY_PUBLIC_KEY, params);
        EVP_PKEY_CTX_free(ctx);
    }
    OSSL_PARAM_free(params);
    return Pkey(key);
}

bool digest_verify(const Pkey& key, const EVP_MD* md, std::string_view data, std::string_view sig) {
    MdCtx ctx(EVP_MD_CTX_new());
    if (!key || !ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, md, nullptr, key.get()) != 1) return false;
    return EVP_DigestVerify(ctx.get(), reinterpret_cast<const unsigned char*>(sig.data()), sig.size(),
                            reinterpret_cast<const unsigned char*>(data.data()), data.size()) == 1;
}

// The DER form of an SSH ECDSA signature (`mpint r, mpint s`).
std::optional<std::string> ecdsa_der(std::string_view sig) {
    wire::Reader rs(sig);
    const auto r = rs.string();
    const auto s = rs.string();
    if (!r || !s) return std::nullopt;
    ECDSA_SIG* es = ECDSA_SIG_new();
    ECDSA_SIG_set0(es, mpint(*r).release(), mpint(*s).release());
    unsigned char* der = nullptr;
    const int len = i2d_ECDSA_SIG(es, &der);
    ECDSA_SIG_free(es);
    if (len <= 0) return std::nullopt;
    std::string out(reinterpret_cast<const char*>(der), static_cast<std::size_t>(len));
    OPENSSL_free(der);
    return out;
}

// Verifies an SSH signature blob (`string alg, string sig`) over `data` with the key `key_blob`.
bool verify(std::string_view key_blob, std::string_view data, std::string_view signature) {
    wire::Reader s(signature);
    const auto alg = s.string();
    const auto sig = s.string();
    wire::Reader k(key_blob);
    const auto key_type = k.string();
    const auto a = k.string();
    const auto b = k.string();
    if (!alg || !sig || !key_type || !a) return false;
    if (*key_type == "ssh-ed25519") {
        if (*alg != "ssh-ed25519" || a->size() != 32) return false;
        const Pkey key(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char*>(a->data()), 32));
        return digest_verify(key, nullptr, data, *sig);
    }
    if (!b) return false;
    const ParamBld bld(OSSL_PARAM_BLD_new());
    if (*key_type == "ssh-rsa") {
        const EVP_MD* md = *alg == "rsa-sha2-256" ? EVP_sha256() : *alg == "rsa-sha2-512" ? EVP_sha512() : *alg == "ssh-rsa" ? EVP_sha1() : nullptr;
        if (!md) return false;
        const auto e = mpint(*a);
        const auto n = mpint(*b);
        OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_N, n.get());
        OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_E, e.get());
        return digest_verify(pkey_from_params("RSA", bld.get()), md, data, *sig);
    }
    if (!key_type->starts_with("ecdsa-sha2-") || *alg != *key_type) return false;
    const char* group = *a == "nistp256" ? "prime256v1" : *a == "nistp384" ? "secp384r1" : *a == "nistp521" ? "secp521r1" : nullptr;
    const EVP_MD* md = *a == "nistp256" ? EVP_sha256() : *a == "nistp384" ? EVP_sha384() : EVP_sha512();
    const auto der = group ? ecdsa_der(*sig) : std::nullopt;
    if (!der) return false;
    OSSL_PARAM_BLD_push_utf8_string(bld.get(), OSSL_PKEY_PARAM_GROUP_NAME, group, 0);
    OSSL_PARAM_BLD_push_octet_string(bld.get(), OSSL_PKEY_PARAM_PUB_KEY, b->data(), b->size());
    return digest_verify(pkey_from_params("EC", bld.get()), md, data, *der);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

std::string_view trim_start(std::string_view s) {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    return s;
}

std::string_view trim(std::string_view s) {
    s = trim_start(s);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

// Splits at the first whitespace character (dropping it), as `split_once(char::is_whitespace)`;
// without one, all of `s` and an empty rest.
std::pair<std::string_view, std::string_view> split_ws(std::string_view s, bool* found = nullptr) {
    const auto i = static_cast<std::size_t>(std::ranges::find_if(s, is_space) - s.begin());
    if (found) *found = i < s.size();
    return i < s.size() ? std::pair{s.substr(0, i), s.substr(i + 1)} : std::pair{s, std::string_view()};
}

bool hashed_matches(std::string_view hashed, const std::string& name) {
    const auto bar = hashed.find('|');
    if (bar == std::string_view::npos) return false;
    const auto salt = wire::base64_decode(hashed.substr(0, bar));
    const auto hash = wire::base64_decode(hashed.substr(bar + 1));
    if (!salt || !hash) return false;
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!HMAC(EVP_sha1(), salt->data(), static_cast<int>(salt->size()), reinterpret_cast<const unsigned char*>(name.data()), name.size(),
              mac, &len)) {
        return false;
    }
    return hash->size() == len && CRYPTO_memcmp(hash->data(), mac, len) == 0;
}

enum class Marker { none, cert_authority, revoked };

struct Entry {
    Marker marker = Marker::none;
    std::string hosts;
    PublicKey key;
    std::filesystem::path file;
    std::size_t line = 0;

    [[nodiscard]] KnownKey known() const { return KnownKey{file, line, key.algorithm(), fingerprint(key)}; }

    [[nodiscard]] bool matches_host(const std::string& name) const {
        if (hosts.starts_with("|1|")) return hashed_matches(std::string_view(hosts).substr(3), name);
        bool matched = false;
        for (const auto part : std::views::split(hosts, ',')) {
            std::string_view pattern(part.begin(), part.end());
            const bool negated = pattern.starts_with('!');
            if (negated) pattern.remove_prefix(1);
            if (!loa::runtime::ssh::wildcard_match(lower(pattern), name)) continue;
            if (negated) return false;
            matched = true;
        }
        return matched;
    }
};

// Parses `known_hosts` text; malformed lines are skipped, as OpenSSH does.
void parse_into(std::string_view text, const std::filesystem::path& file, std::vector<Entry>& out) {
    std::size_t index = 0;
    for (const auto part : std::views::split(text, '\n')) {
        ++index;
        const auto line = trim(std::string_view(part.begin(), part.end()));
        if (line.empty() || line.starts_with('#')) continue;
        Marker marker = Marker::none;
        std::string_view rest = line;
        if (line.starts_with('@')) {
            const auto [word, after] = split_ws(line.substr(1));
            if (word == "cert-authority") marker = Marker::cert_authority;
            else if (word == "revoked") marker = Marker::revoked;
            else continue;
            rest = trim_start(after);
        }
        bool found = false;
        const auto [hosts, key_text] = split_ws(rest, &found);
        auto key = found ? PublicKey::from_openssh(trim(key_text)) : std::nullopt;
        if (key) out.push_back(Entry{marker, std::string(hosts), std::move(*key), file, index});
    }
}

const Entry* find(const std::vector<const Entry*>& entries, Marker marker, const PublicKey& key) {
    const auto it = std::ranges::find_if(entries, [&](const Entry* e) { return e->marker == marker && e->key.key_data() == key; });
    return it == entries.end() ? nullptr : *it;
}

HostKeyStatus check_key(const std::vector<const Entry*>& entries, const PublicKey& key) {
    if (const auto* e = find(entries, Marker::revoked, key)) return {HostKeyStatus::Kind::revoked, e->known(), {}};
    if (find(entries, Marker::none, key)) return {HostKeyStatus::Kind::trusted, {}, {}};
    HostKeyStatus status{HostKeyStatus::Kind::unknown, {}, {}};
    for (const auto* e : entries) {
        if (e->marker == Marker::none) status.previous.push_back(e->known());
    }
    if (!status.previous.empty()) status.kind = HostKeyStatus::Kind::changed;
    return status;
}

HostKeyStatus check_certificate(const std::vector<const Entry*>& entries, const PublicKey& presented, std::string_view hostname) {
    const auto cert = parse_cert(presented.blob);
    const auto ca = cert ? PublicKey::from_blob(cert->signature_key) : std::nullopt;
    if (ca) {
        if (const auto* e = find(entries, Marker::revoked, *ca)) return {HostKeyStatus::Kind::revoked, e->known(), {}};
        const bool principal_ok = cert->principals.empty() || std::ranges::contains(cert->principals, hostname);
        const auto now = loa::runtime::time::now_secs();
        if (find(entries, Marker::cert_authority, *ca) && cert->cert_type == 2 && principal_ok &&
            verify(cert->signature_key, cert->signed_data, cert->signature) && cert->valid_after <= now && now < cert->valid_before) {
            return {HostKeyStatus::Kind::trusted, {}, {}};
        }
    }
    // Not vouched for by a CA on file: judge the certified key itself.
    return check_key(entries, presented.key_data());
}

} // namespace

std::optional<PublicKey> PublicKey::from_blob(std::string blob) {
    wire::Reader r(blob);
    const auto type = r.string();
    if (!type || type->empty()) return std::nullopt;
    std::string t(*type);
    return PublicKey{std::move(t), std::move(blob)};
}

std::optional<PublicKey> PublicKey::from_openssh(std::string_view line) {
    const auto [type, rest] = split_ws(trim(line));
    const auto data = split_ws(trim_start(rest)).first;
    if (type.empty() || data.empty()) return std::nullopt;
    auto blob = wire::base64_decode(data);
    auto key = blob ? from_blob(std::move(*blob)) : std::nullopt;
    if (!key || key->type != type) return std::nullopt;
    return key;
}

bool PublicKey::is_certificate() const noexcept { return type.ends_with(CERT_SUFFIX); }

std::string PublicKey::to_openssh() const { return type + " " + wire::base64_encode(blob); }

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
    auto b64 = wire::base64_encode(std::string_view(reinterpret_cast<const char*>(digest), sizeof digest));
    while (b64.ends_with('=')) b64.pop_back();
    return "SHA256:" + b64;
}

Result<HostKeyStatus> KnownHosts::check(std::string_view hostname, std::uint16_t port, const PublicKey& presented) const {
    const auto name = lower(host_name(hostname, port));
    std::vector<Entry> all;
    for (const auto& path : files_) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec) && !ec) continue;
            return std::unexpected(Error::io(path.string(), std::error_code(errno, std::generic_category()).message()));
        }
        std::ostringstream text;
        text << in.rdbuf();
        parse_into(text.str(), path, all);
    }
    std::vector<const Entry*> entries;
    for (const auto& e : all) {
        if (e.matches_host(name)) entries.push_back(&e);
    }
    if (presented.is_certificate()) return check_certificate(entries, presented, hostname);
    return check_key(entries, presented);
}

Result<void> KnownHosts::add(std::string_view hostname, std::uint16_t port, const PublicKey& key) const {
    const auto fail = [&](std::string message) { return std::unexpected(Error::known_hosts(write_to_.string(), std::move(message))); };
    const auto line = key.key_data().to_openssh();
    std::lock_guard guard(write_lock_);
    std::error_code ec;
    if (write_to_.has_parent_path()) {
        std::filesystem::create_directories(write_to_.parent_path(), ec);
        if (ec) return fail(ec.message());
    }
    bool needs_newline = false;
    if (std::ifstream in(write_to_, std::ios::binary | std::ios::ate); in) {
        const auto size = static_cast<std::streamoff>(in.tellg());
        if (size > 0) {
            in.seekg(size - 1);
            needs_newline = in.get() != '\n';
        }
    } else if (std::filesystem::exists(write_to_, ec)) {
        return fail("cannot read the file");
    }
    const auto text = std::string(needs_newline ? "\n" : "") + host_name(hostname, port) + " " + line + "\n";
    std::ofstream out(write_to_, std::ios::binary | std::ios::app);
    if (!out || !(out << text) || !out.flush()) return fail(std::error_code(errno, std::generic_category()).message());
    return {};
}

} // namespace loa::remote
