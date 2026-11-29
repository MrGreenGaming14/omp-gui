// HTTP over libcurl (system CA store, redirects followed) and the GitHub/npm feeds.

#include <algorithm>
#include <charconv>

#include <curl/curl.h>

#include "loa/runtime/time.hpp"
#include "net.hpp"

namespace loa::updater {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}
std::string_view trim(std::string_view s) {
    auto b = s.find_first_not_of(" \t\r\n\f\v");
    return b == s.npos ? std::string_view() : s.substr(b, s.find_last_not_of(" \t\r\n\f\v") - b + 1);
}

struct Transfer {
    CURL* curl;
    const OnHead& on_head;
    const OnChunk& on_chunk;
    Headers headers;
    bool head_done = false;
    std::optional<Error> error;

    static size_t header(char* data, size_t size, size_t n, void* self) {
        auto& t = *static_cast<Transfer*>(self);
        const std::string_view line(data, size * n);
        if (line.starts_with("HTTP/")) t.headers.clear(), t.head_done = false;
        else if (auto colon = line.find(':'); colon != line.npos) t.headers.emplace_back(lower(trim(line.substr(0, colon))), trim(line.substr(colon + 1)));
        return size * n;
    }
    bool head() {
        if (head_done) return !error;
        head_done = true;
        long status = 0;
        curl_off_t length = -1;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
        if (auto e = on_head(status, headers, length >= 0 ? std::optional<std::uint64_t>(length) : std::nullopt)) error = std::move(*e);
        return !error;
    }
    static size_t write(char* data, size_t size, size_t n, void* self) {
        auto& t = *static_cast<Transfer*>(self);
        long status = 0;
        curl_easy_getinfo(t.curl, CURLINFO_RESPONSE_CODE, &status);
        if (status < 200 || (status >= 300 && status < 400 && header_value(t.headers, "location"))) return size * n;
        if (!t.head()) return 0;
        if (auto e = t.on_chunk(std::span<const char>(data, size * n))) return t.error = std::move(*e), 0;
        return size * n;
    }
};

} // namespace

std::optional<std::string> header_value(const Headers& headers, std::string_view name) {
    for (const auto& [k, v] : headers)
        if (k == name) return v;
    return std::nullopt;
}

std::optional<std::uint64_t> header_number(const Headers& headers, std::string_view name) {
    auto v = header_value(headers, name);
    std::uint64_t out = 0;
    if (!v || v->empty() || std::from_chars(v->data(), v->data() + v->size(), out).ptr != v->data() + v->size()) return std::nullopt;
    return out;
}

Result<> http_stream(const std::string& url, const Headers& request, const OnHead& on_head, const OnChunk& on_chunk) {
    static const bool init = (curl_global_init(CURL_GLOBAL_DEFAULT), true);
    (void)init;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl) return fail(Errc::io, "request to " + url + " failed: cannot create a curl handle");
    curl_slist* list = nullptr;
    for (const auto& [k, v] : request) list = curl_slist_append(list, (k + ": " + v).c_str());
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list_guard(list, &curl_slist_free_all);
    Transfer t{curl.get(), on_head, on_chunk};
    char message[CURL_ERROR_SIZE] = {};
    CURL* h = curl.get();
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "loa-updater/0.1.0");
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, &Transfer::header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &t);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &Transfer::write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &t);
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, message);
    const auto code = curl_easy_perform(h);
    if (t.error) return std::unexpected(std::move(*t.error));
    if (code != CURLE_OK) return fail(Errc::io, "request to " + url + " failed: " + (message[0] ? message : curl_easy_strerror(code)));
    if (!t.head()) return std::unexpected(std::move(*t.error));
    return {};
}

Result<Response> http_get(const std::string& url, const Headers& request) {
    Response r;
    auto ok = http_stream(
        url, request,
        [&](long status, const Headers& h, std::optional<std::uint64_t>) -> std::optional<Error> {
            r.status = status, r.headers = h;
            return std::nullopt;
        },
        [&](std::span<const char> chunk) -> std::optional<Error> {
            r.body.append(chunk.data(), chunk.size());
            return std::nullopt;
        });
    if (!ok) return std::unexpected(ok.error());
    return r;
}

Error http_status(const std::string& url, long status, const Headers& headers) {
    if (status == 403 || status == 429) {
        const auto remaining = header_number(headers, "x-ratelimit-remaining");
        const auto reset = header_number(headers, "x-ratelimit-reset");
        const auto after = header_number(headers, "retry-after");
        const auto now = runtime::time::now_secs();
        std::optional<std::uint64_t> at;
        if (remaining == 0u && reset) at = *reset;
        else if (after) at = now + *after;
        else if (remaining == 0u) at = now + 60;
        if (at) return Error(Errc::busy, "rate limited until unix time " + std::to_string(*at));
    }
    return Error(Errc::rejected, url + " answered HTTP " + std::to_string(status));
}

// ---- feeds ----

const Release* newest(const std::vector<Release>& releases, const Version& current, Prereleases policy, const Version* pin) {
    if (pin) {
        if (*pin == current) return nullptr;
        auto it = std::ranges::find(releases, *pin, &Release::version);
        return it == releases.end() ? nullptr : &*it;
    }
    const Release* best = nullptr;
    for (const auto& r : releases)
        if (r.version > current && (policy == Prereleases::Include || r.version.pre.empty()) && (!best || !(r.version < best->version))) best = &r;
    return best;
}

std::string changelog_text(const std::vector<Release>& releases, const Version& from, const Version& to) {
    std::vector<const Release*> picked;
    for (const auto& r : releases)
        if (r.version > from && r.version <= to && !trim(r.notes).empty()) picked.push_back(&r);
    std::ranges::stable_sort(picked, [](auto* a, auto* b) { return a->version < b->version; });
    std::string out;
    for (const auto* r : picked) out += (out.empty() ? "## " : "\n## ") + r->version.to_string() + "\n\n" + std::string(trim(r->notes)) + "\n";
    return out;
}

namespace {
struct GhAsset {
    std::string name, browser_download_url;
    std::optional<std::uint64_t> size;
    std::optional<std::string> digest;
};
LOA_FIELDS(GhAsset) {
    f("name", s.name, settings::Required);
    f("browser_download_url", s.browser_download_url, settings::Required);
    f("size", s.size);
    f("digest", s.digest);
}
struct GhRelease {
    std::string tag_name;
    bool draft = false, prerelease = false;
    std::optional<std::string> body, published_at;
    std::vector<GhAsset> assets;
};
LOA_FIELDS(GhRelease) {
    f("tag_name", s.tag_name, settings::Required);
    f("draft", s.draft);
    f("prerelease", s.prerelease);
    f("body", s.body);
    f("published_at", s.published_at);
    f("assets", s.assets);
}
struct NpmDist {
    std::string tarball;
    std::optional<std::string> integrity;
};
LOA_FIELDS(NpmDist) {
    f("tarball", s.tarball, settings::Required);
    f("integrity", s.integrity);
}
struct NpmVersion {
    NpmDist dist;
    json::Value deprecated;
};
LOA_FIELDS(NpmVersion) {
    f("dist", s.dist, settings::Required);
    f("deprecated", s.deprecated);
}

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    for (auto at = s.find(from); at != s.npos; at = s.find(from, at + to.size())) s.replace(at, from.size(), to);
    return s;
}
std::optional<std::string> sha256_hex(std::string_view s) {
    if (s.size() != 64 || !std::ranges::all_of(s, [](unsigned char c) { return std::isxdigit(c); })) return std::nullopt;
    return lower(s);
}
// The sha512 of an npm `integrity` string, as hex.
std::optional<std::string> sha512_hex(std::string_view integrity) {
    constexpr std::string_view B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (auto at = integrity.find("sha512-"); at != integrity.npos; at = integrity.find("sha512-", at + 1)) {
        auto part = integrity.substr(at + 7);
        part = part.substr(0, std::min(part.find_first_of(" \t\r\n?"), part.size()));
        std::vector<std::uint8_t> bytes;
        std::uint32_t acc = 0;
        int bits = 0;
        for (char c : part) {
            if (c == '=') break;
            auto v = B64.find(c);
            if (v == B64.npos) return std::nullopt;
            acc = acc << 6 | static_cast<std::uint32_t>(v), bits += 6;
            if (bits >= 8) bytes.push_back(static_cast<std::uint8_t>(acc >> (bits -= 8)));
        }
        if (bytes.size() == 64) return to_hex(bytes);
    }
    return std::nullopt;
}

struct Listing {
    json::Value value;
    std::optional<std::string> etag;
    std::optional<RateLimit> rate_limit;
};
Result<std::optional<Listing>> conditional(const std::string& url, Headers headers, const CachedFeed* cached) {
    if (cached && cached->etag) headers.emplace_back("If-None-Match", *cached->etag);
    auto r = http_get(url, headers);
    if (!r) return std::unexpected(r.error());
    if (r->status == 304) return std::optional<Listing>();
    if (r->status < 200 || r->status >= 300) return std::unexpected(http_status(url, r->status, r->headers));
    auto value = json::parse(r->body);
    if (!value) return fail(Errc::parse, url + " returned malformed JSON: " + value.error().msg);
    auto remaining = header_number(r->headers, "x-ratelimit-remaining"), reset = header_number(r->headers, "x-ratelimit-reset");
    return std::optional(Listing{std::move(*value), header_value(r->headers, "etag"),
                                 remaining && reset ? std::optional(RateLimit{*remaining, *reset}) : std::nullopt});
}

Result<std::optional<Artifact>> gh_artifact(const std::string& name, const std::vector<GhAsset>& assets) {
    auto find = [&](const std::string& n) {
        auto it = std::ranges::find(assets, n, &GhAsset::name);
        return it == assets.end() ? nullptr : &*it;
    };
    const auto* asset = find(name);
    if (!asset) return std::optional<Artifact>();
    std::optional<std::string> sum;
    if (asset->digest && asset->digest->starts_with("sha256:")) sum = sha256_hex(asset->digest->substr(7));
    if (const auto* sidecar = sum ? nullptr : find(name + ".sha256")) {
        auto r = http_get(sidecar->browser_download_url, {});
        if (!r) return std::unexpected(r.error());
        if (r->status < 200 || r->status >= 300) return std::unexpected(http_status(sidecar->browser_download_url, r->status, r->headers));
        const auto text = trim(r->body);
        sum = sha256_hex(text.substr(0, std::min(text.find_first_of(" \t\r\n"), text.size())));
    }
    const auto l = lower(name);
    Artifact out{name, asset->browser_download_url, asset->size};
    if (sum) out.checksum = Checksum{Checksum::Algorithm::Sha256, *sum};
    out.format = l.ends_with(".tar.gz") || l.ends_with(".tgz") ? ArchiveFormat::TarGz : l.ends_with(".zip") ? ArchiveFormat::Zip : ArchiveFormat::Raw;
    if (const auto* sig = find(name + ".sig")) out.signature_url = sig->browser_download_url;
    return std::optional(std::move(out));
}

Result<FeedResponse> github(const Product& product, const Listing& listing, const std::string& url) {
    auto releases = settings::from_json<std::vector<GhRelease>>(listing.value);
    if (!releases) return fail(Errc::parse, url + " returned malformed JSON: " + releases.error().msg);
    FeedResponse out{false, CachedFeed{listing.etag, {}}, listing.rate_limit};
    for (const auto& r : *releases) {
        auto version = Version::parse(r.tag_name.starts_with('v') ? r.tag_name.substr(1) : r.tag_name);
        if (!version || r.draft || (r.prerelease && product.prereleases == Prereleases::Stable)) continue;
        std::optional<Artifact> artifact;
        if (product.asset) {
            auto found = gh_artifact(replace_all(*product.asset, "{version}", version->to_string()), r.assets);
            if (!found) return std::unexpected(found.error());
            artifact = std::move(*found);
        }
        out.feed.releases.push_back({product.id, std::move(*version), r.body.value_or(""), r.published_at, std::move(artifact)});
    }
    return out;
}

Result<FeedResponse> npm(const Product& product, const Listing& listing, const std::string& url) {
    const auto& v = listing.value;
    auto versions = settings::from_json<std::map<std::string, NpmVersion>>(v.find("versions") ? *v.find("versions") : json::Object{});
    if (!versions) return fail(Errc::parse, url + " returned malformed JSON: " + versions.error().msg);
    std::optional<Version> cap;
    if (const auto* latest = v.find("dist-tags") ? v.find("dist-tags")->find("latest") : nullptr;
        latest && latest->as_string() && product.prereleases == Prereleases::Stable) {
        auto parsed = Version::parse(*latest->as_string());
        if (!parsed) return fail(Errc::parse, "feed: invalid version \"" + *latest->as_string() + "\"");
        cap = *parsed;
    }
    FeedResponse out{false, CachedFeed{listing.etag, {}}, std::nullopt};
    for (const auto& [key, entry] : *versions) {
        auto version = Version::parse(key);
        if (!version || !entry.deprecated.is_null() || (cap && *version > *cap)) continue;
        const auto& tarball = entry.dist.tarball;
        std::string name = tarball.substr(tarball.rfind('/') == std::string::npos ? 0 : tarball.rfind('/') + 1);
        Artifact a{name.empty() ? "package.tgz" : name, tarball};
        if (auto hex = entry.dist.integrity ? sha512_hex(*entry.dist.integrity) : std::nullopt) a.checksum = Checksum{Checksum::Algorithm::Sha512, *hex};
        a.format = ArchiveFormat::NpmTarball;
        std::optional<std::string> published;
        if (const auto* t = v.find("time") ? v.find("time")->find(key) : nullptr; t && t->as_string()) published = *t->as_string();
        out.feed.releases.push_back({product.id, std::move(*version), "", std::move(published), std::move(a)});
    }
    return out;
}
} // namespace

Result<FeedResponse> fetch(const Product& product, const CachedFeed* cached, const std::string& base_url, const std::optional<std::string>& token) {
    std::string base = base_url;
    while (base.ends_with('/')) base.pop_back();
    const bool gh = product.feed.type == Feed::Type::GitHub;
    const std::string url = gh ? base + "/repos/" + product.feed.owner + "/" + product.feed.repo + "/releases?per_page=100"
                               : base + "/" + replace_all(product.feed.package, "/", "%2F");
    Headers headers = gh ? Headers{{"Accept", "application/vnd.github+json"}, {"X-GitHub-Api-Version", "2022-11-28"}}
                         : Headers{{"Accept", "application/json"}};
    if (gh && token) headers.emplace_back("Authorization", "Bearer " + *token);
    auto listing = conditional(url, std::move(headers), cached);
    if (!listing) return std::unexpected(listing.error());
    if (!*listing) return FeedResponse{true, {}, std::nullopt};
    return gh ? github(product, **listing, url) : npm(product, **listing, url);
}

} // namespace loa::updater
