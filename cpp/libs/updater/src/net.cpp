// The libcurl client and the GitHub/npm release feeds read through it with conditional requests.

#include <curl/curl.h>

#include <algorithm>
#include <charconv>

#include "loa/runtime/time.hpp"
#include "util.hpp"

namespace loa::updater {

using namespace detail;

namespace {

// The workspace version the Rust client reports in its user agent.
constexpr const char* USER_AGENT = "loa-updater/0.1.0";

std::string lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string_view trim(std::string_view s, std::string_view ws = " \t\r\n") {
    const auto start = s.find_first_not_of(ws);
    if (start == std::string_view::npos) return {};
    return s.substr(start, s.find_last_not_of(ws) - start + 1);
}

struct Transfer {
    CURL* curl = nullptr;
    const Http::OnHead* on_head = nullptr;
    const Http::OnChunk* on_chunk = nullptr;
    HttpHeaders headers;
    bool head_done = false;
    std::optional<Error> error;

    // The status line of each response (redirects included) starts a fresh header set.
    static size_t header(char* data, size_t size, size_t n, void* self_ptr) {
        auto& self = *static_cast<Transfer*>(self_ptr);
        const std::string_view line(data, size * n);
        if (line.starts_with("HTTP/")) {
            self.headers.entries.clear();
            self.head_done = false;
        } else if (const auto colon = line.find(':'); colon != std::string_view::npos) {
            self.headers.entries.emplace_back(lower(trim(line.substr(0, colon))), std::string(trim(line.substr(colon + 1))));
        }
        return size * n;
    }

    // Runs `on_head` once, before the first body byte or at the end of a bodiless response.
    bool head() {
        if (head_done) return !error;
        head_done = true;
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_off_t length = -1;
        curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
        std::optional<std::uint64_t> content_length;
        if (length >= 0) content_length = static_cast<std::uint64_t>(length);
        if (auto e = (*on_head)(status, headers, content_length)) error = std::move(*e);
        return !error;
    }

    static size_t write(char* data, size_t size, size_t n, void* self_ptr) {
        auto& self = *static_cast<Transfer*>(self_ptr);
        long status = 0;
        curl_easy_getinfo(self.curl, CURLINFO_RESPONSE_CODE, &status);
        // libcurl calls this for redirect bodies too; only the final response reaches the caller.
        if (status < 200 || (status >= 300 && status < 400 && self.headers.get("location"))) return size * n;
        if (!self.head()) return 0;
        if (auto e = (*self.on_chunk)(std::span<const char>(data, size * n))) {
            self.error = std::move(*e);
            return 0;
        }
        return size * n;
    }
};

} // namespace

std::optional<std::string> HttpHeaders::get(std::string_view name) const {
    for (const auto& [k, v] : entries)
        if (k == name) return v;
    return std::nullopt;
}

std::optional<std::uint64_t> HttpHeaders::number(std::string_view name) const {
    const auto v = get(name);
    if (!v) return std::nullopt;
    const auto text = trim(*v);
    std::uint64_t out = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    if (ec != std::errc{} || ptr != text.data() + text.size() || text.empty()) return std::nullopt;
    return out;
}

Http::Http() {
    static const bool done = (curl_global_init(CURL_GLOBAL_DEFAULT), true);
    (void)done;
}

Result<> Http::stream(const std::string& url, const RequestHeaders& headers, const OnHead& on_head, const OnChunk& on_chunk) const {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl) return std::unexpected(Error::http(url, "cannot create a curl handle"));
    curl_slist* list = nullptr;
    for (const auto& [k, v] : headers) list = curl_slist_append(list, (k + ": " + v).c_str());
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list_guard(list, &curl_slist_free_all);
    Transfer t{curl.get(), &on_head, &on_chunk};
    char message[CURL_ERROR_SIZE] = {};
    CURL* h = curl.get();
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(h, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
    // reqwest's 60 s read timeout: abort when nothing arrives for a minute.
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    // No Accept-Encoding, so artifacts arrive (and hash) as published.
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, &Transfer::header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &t);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &Transfer::write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &t);
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, message);
    const auto code = curl_easy_perform(h);
    if (t.error) return std::unexpected(std::move(*t.error));
    if (code != CURLE_OK) return std::unexpected(Error::http(url, message[0] ? message : curl_easy_strerror(code)));
    if (!t.head()) return std::unexpected(std::move(*t.error));
    return {};
}

Result<HttpResponse> Http::get(const std::string& url, const RequestHeaders& headers) const {
    HttpResponse response;
    const auto r = stream(
        url, headers,
        [&](long status, const HttpHeaders& h, std::optional<std::uint64_t>) -> std::optional<Error> {
            response.status = status;
            response.headers = h;
            return std::nullopt;
        },
        [&](std::span<const char> chunk) -> std::optional<Error> {
            response.body.append(chunk.data(), chunk.size());
            return std::nullopt;
        });
    if (!r) return std::unexpected(r.error());
    return response;
}

namespace feeds {

using loa::settings::ArchiveFormat;
using loa::settings::Artifact;
using loa::settings::Checksum;

const Release* newest(const std::vector<Release>& releases, const Version& current, PrereleasePolicy policy, const Version* pin) {
    if (pin) {
        if (*pin == current) return nullptr;
        const auto it = std::ranges::find(releases, *pin, &Release::version);
        return it == releases.end() ? nullptr : &*it;
    }
    const Release* best = nullptr;
    for (const auto& r : releases) {
        if (!(r.version > current) || (policy != PrereleasePolicy::Include && !r.version.pre.empty())) continue;
        // `max_by` keeps the last of equal maxima.
        if (!best || !(r.version < best->version)) best = &r;
    }
    return best;
}

std::vector<const Release*> between(const std::vector<Release>& releases, const Version& from, const Version& to) {
    std::vector<const Release*> out;
    for (const auto& r : releases)
        if (r.version > from && r.version <= to) out.push_back(&r);
    std::ranges::stable_sort(out, [](const Release* a, const Release* b) { return a->version < b->version; });
    return out;
}

std::string cache_key(const Product& product) {
    const std::string policy = product.prereleases == PrereleasePolicy::Stable ? "stable" : "include";
    const std::string source = product.feed.type == Feed::Type::GitHub ? "github:" + product.feed.owner + "/" + product.feed.repo
                                                                       : "npm:" + product.feed.package;
    return product.id + "|" + source + "|" + policy + "|" + product.asset.value_or("");
}

namespace {

struct Listing {
    Json value;
    std::optional<std::string> etag;
    std::optional<RateLimit> rate_limit;
};

// A 403 or 429 with an exhausted limit or a `retry-after` is rate limited; anything else is a status error.
Error reject(const std::string& url, long status, const HttpHeaders& headers) {
    if (status == 403 || status == 429) {
        const auto remaining = headers.number("x-ratelimit-remaining");
        const auto reset = headers.number("x-ratelimit-reset");
        const auto retry_after = headers.number("retry-after");
        const auto now = loa::runtime::time::now_secs();
        const auto saturating = [](std::uint64_t a, std::uint64_t b) { return a + b < a ? ~std::uint64_t{0} : a + b; };
        std::optional<std::uint64_t> retry_at;
        if (remaining == 0u && reset) retry_at = *reset;
        else if (retry_after) retry_at = saturating(now, *retry_after);
        // Exhausted without a reset time: GitHub asks clients to wait at least a minute.
        else if (remaining == 0u) retry_at = saturating(now, 60);
        if (retry_at) return Error::rate_limited(*retry_at);
    }
    return Error::status(url, status);
}

// A GET with the cached ETag reading a JSON answer; none when the feed answered 304.
Result<std::optional<Listing>> conditional(const Http& client, const std::string& url, Http::RequestHeaders headers, const CachedFeed* cached) {
    if (cached && cached->etag) headers.emplace_back("If-None-Match", *cached->etag);
    auto response = client.get(url, headers);
    if (!response) return std::unexpected(response.error());
    if (response->status == 304) return std::optional<Listing>{};
    if (response->status < 200 || response->status >= 300) return std::unexpected(reject(url, response->status, response->headers));
    auto value = loa::runtime::json::parse(response->body);
    if (!value) return std::unexpected(Error::feed(url + " returned malformed JSON: " + value.error().message()));
    std::optional<RateLimit> rate_limit;
    const auto remaining = response->headers.number("x-ratelimit-remaining");
    const auto reset = response->headers.number("x-ratelimit-reset");
    if (remaining && reset) rate_limit = RateLimit{*remaining, *reset};
    return std::optional<Listing>{Listing{std::move(*value), response->headers.get("etag"), rate_limit}};
}

Error wrong_feed(const Product& product) { return Error::feed(product.id + " is not published on this feed"); }

std::string trim_end_slashes(std::string s) {
    while (s.ends_with('/')) s.pop_back();
    return s;
}

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) s.replace(at, from.size(), to);
    return s;
}

std::optional<std::string> sha256_hex(std::string_view s) {
    if (s.size() != 64 || !std::ranges::all_of(s, [](unsigned char c) { return std::isxdigit(c); })) return std::nullopt;
    return lower(s);
}

ArchiveFormat format_of(std::string_view name) {
    const auto l = lower(name);
    if (l.ends_with(".tar.gz") || l.ends_with(".tgz")) return ArchiveFormat::TarGz;
    return l.ends_with(".zip") ? ArchiveFormat::Zip : ArchiveFormat::Raw;
}

// Strict standard base64 with padding.
std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view text) {
    static constexpr std::string_view ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (text.size() % 4) return std::nullopt;
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i < text.size(); i += 4) {
        std::uint32_t n = 0;
        int pad = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const char c = text[i + j];
            const auto v = ALPHABET.find(c);
            if (c == '=' && i + 4 == text.size() && j >= 2) ++pad;
            else if (pad || v == std::string_view::npos) return std::nullopt;
            n = n << 6 | (c == '=' ? 0 : static_cast<std::uint32_t>(v));
        }
        out.push_back(static_cast<std::uint8_t>(n >> 16));
        if (pad < 2) out.push_back(static_cast<std::uint8_t>(n >> 8));
        if (pad < 1) out.push_back(static_cast<std::uint8_t>(n));
    }
    return out;
}

// The SHA-512 of an SRI `integrity` string (`sha512-<base64>`), as hex.
std::optional<std::string> sha512_hex(std::string_view integrity) {
    std::size_t start = 0;
    while (start < integrity.size()) {
        while (start < integrity.size() && std::isspace(static_cast<unsigned char>(integrity[start]))) ++start;
        auto end = start;
        while (end < integrity.size() && !std::isspace(static_cast<unsigned char>(integrity[end]))) ++end;
        auto part = integrity.substr(start, end - start);
        start = end;
        if (!part.starts_with("sha512-")) continue;
        part.remove_prefix(7);
        auto bytes = base64_decode(part.substr(0, part.find('?')));
        if (bytes && bytes->size() == 64) return to_hex(*bytes);
    }
    return std::nullopt;
}

struct GhAsset {
    std::string name;
    std::string url;
    std::optional<std::uint64_t> size;
    std::optional<std::string> digest;
};

struct GhRelease {
    std::string tag_name;
    bool draft = false;
    bool prerelease = false;
    std::optional<std::string> body;
    std::optional<std::string> published_at;
    std::vector<GhAsset> assets;
};

std::vector<GhRelease> gh_releases(const Json& v) {
    std::vector<GhRelease> out;
    for (const auto& item : array(v)) {
        const auto& o = object(item, "struct GhRelease");
        GhRelease r{string(required(o, "tag_name"))};
        if (const auto* d = field(o, "draft")) r.draft = boolean(*d);
        if (const auto* p = field(o, "prerelease")) r.prerelease = boolean(*p);
        r.body = opt_string(field(o, "body"));
        r.published_at = opt_string(field(o, "published_at"));
        if (const auto* assets = field(o, "assets")) {
            for (const auto& a : array(*assets)) {
                const auto& ao = object(a, "struct GhAsset");
                GhAsset asset{string(required(ao, "name")), string(required(ao, "browser_download_url")), std::nullopt, opt_string(field(ao, "digest"))};
                if (const auto* s = field(ao, "size"); s && !s->is_null()) asset.size = u64(*s);
                r.assets.push_back(std::move(asset));
            }
        }
        out.push_back(std::move(r));
    }
    return out;
}

// The asset `name` with its checksum (asset digest or `.sha256` sidecar) and `.sig` URL.
Result<std::optional<Artifact>> gh_artifact(const Http& client, const std::string& name, const std::vector<GhAsset>& assets) {
    const auto find = [&](const std::string& n) -> const GhAsset* {
        const auto it = std::ranges::find(assets, n, &GhAsset::name);
        return it == assets.end() ? nullptr : &*it;
    };
    const auto* asset = find(name);
    if (!asset) return std::optional<Artifact>{};
    std::optional<std::string> checksum;
    if (asset->digest && asset->digest->starts_with("sha256:")) checksum = sha256_hex(std::string_view(*asset->digest).substr(7));
    if (const auto* sidecar = checksum ? nullptr : find(name + ".sha256")) {
        // `<hex>` or `<hex>  <file>`; none leaves the artifact unverifiable.
        auto response = client.get(sidecar->url);
        if (!response) return std::unexpected(response.error());
        if (response->status < 200 || response->status >= 300) return std::unexpected(reject(sidecar->url, response->status, response->headers));
        const auto text = trim(response->body, " \t\r\n\f\v");
        if (!text.empty()) checksum = sha256_hex(text.substr(0, text.find_first_of(" \t\r\n\f\v")));
    }
    Artifact out;
    out.name = name;
    out.url = asset->url;
    out.size = asset->size;
    if (checksum) out.checksum = Checksum{Checksum::Algorithm::Sha256, *checksum};
    out.format = format_of(name);
    if (const auto* sig = find(name + ".sig")) out.signature_url = sig->url;
    return std::optional<Artifact>{std::move(out)};
}

} // namespace

Result<FeedResponse> GitHub::fetch(const Product& product, const CachedFeed* cached) const {
    if (product.feed.type != Feed::Type::GitHub) return std::unexpected(wrong_feed(product));
    const auto url = trim_end_slashes(api) + "/repos/" + product.feed.owner + "/" + product.feed.repo + "/releases?per_page=100";
    Http::RequestHeaders headers{{"Accept", "application/vnd.github+json"}, {"X-GitHub-Api-Version", "2022-11-28"}};
    if (token) headers.emplace_back("Authorization", "Bearer " + *token);
    auto listing = conditional(client, url, std::move(headers), cached);
    if (!listing) return std::unexpected(listing.error());
    if (!*listing) return FeedResponse{true, {}, std::nullopt};
    auto listed = decoding([&] { return gh_releases((*listing)->value); });
    if (!listed) return std::unexpected(Error::feed(url + " returned malformed JSON: " + listed.error()));
    FeedResponse response{false, CachedFeed{(*listing)->etag, {}}, (*listing)->rate_limit};
    for (auto& release : *listed) {
        std::string_view tag = release.tag_name;
        if (tag.starts_with('v')) tag.remove_prefix(1);
        auto version = Version::parse(tag);
        if (!version || release.draft || (release.prerelease && product.prereleases == PrereleasePolicy::Stable)) continue;
        std::optional<Artifact> art;
        if (product.asset) {
            auto found = gh_artifact(client, replace_all(*product.asset, "{version}", version->to_string()), release.assets);
            if (!found) return std::unexpected(found.error());
            art = std::move(*found);
        }
        response.feed.releases.push_back(Release{product.id, std::move(*version), release.body.value_or(""), release.published_at, std::move(art)});
    }
    return response;
}

Result<FeedResponse> Npm::fetch(const Product& product, const CachedFeed* cached) const {
    if (product.feed.type != Feed::Type::Npm) return std::unexpected(wrong_feed(product));
    const auto url = trim_end_slashes(registry) + "/" + replace_all(product.feed.package, "/", "%2F");
    auto listing = conditional(client, url, {{"Accept", "application/json"}}, cached);
    if (!listing) return std::unexpected(listing.error());
    if (!*listing) return FeedResponse{true, {}, std::nullopt};

    struct Entry {
        std::string tarball;
        std::optional<std::string> integrity;
        bool deprecated = false;
    };
    struct Packument {
        std::map<std::string, std::string> dist_tags;
        std::map<std::string, Entry> versions;
        std::map<std::string, std::optional<std::string>> time;
    };
    auto packument = decoding([&] {
        const auto& o = object((*listing)->value, "struct Packument");
        Packument p;
        if (const auto* tags = field(o, "dist-tags"))
            for (const auto& [k, v] : object(*tags, "a map")) p.dist_tags.insert_or_assign(k, string(v));
        if (const auto* versions = field(o, "versions")) {
            for (const auto& [k, v] : object(*versions, "a map")) {
                const auto& vo = object(v, "struct NpmVersion");
                const auto& dist = object(required(vo, "dist"), "struct Dist");
                const auto* deprecated = field(vo, "deprecated");
                p.versions.insert_or_assign(k, Entry{string(required(dist, "tarball")), opt_string(field(dist, "integrity")),
                                                     deprecated && !deprecated->is_null()});
            }
        }
        if (const auto* time = field(o, "time"))
            for (const auto& [k, v] : object(*time, "a map")) p.time.insert_or_assign(k, v.as_string() ? std::optional(*v.as_string()) : std::nullopt);
        return p;
    });
    if (!packument) return std::unexpected(Error::feed(url + " returned malformed JSON: " + packument.error()));

    std::optional<Version> cap;
    if (const auto latest = packument->dist_tags.find("latest");
        latest != packument->dist_tags.end() && product.prereleases == PrereleasePolicy::Stable) {
        auto parsed = Version::parse(latest->second);
        if (!parsed) return std::unexpected(Error::feed("invalid version " + debug_str(latest->second) + ": " + parsed.error().message()));
        cap = std::move(*parsed);
    }
    FeedResponse response{false, CachedFeed{(*listing)->etag, {}}, std::nullopt};
    for (const auto& [key, entry] : packument->versions) {
        auto version = Version::parse(key);
        if (!version || entry.deprecated || (cap && *version > *cap)) continue;
        const auto slash = entry.tarball.rfind('/');
        std::string name = slash == std::string::npos ? entry.tarball : entry.tarball.substr(slash + 1);
        Artifact artifact;
        artifact.name = name.empty() ? "package.tgz" : std::move(name);
        artifact.url = entry.tarball;
        if (entry.integrity)
            if (auto hex = sha512_hex(*entry.integrity)) artifact.checksum = Checksum{Checksum::Algorithm::Sha512, std::move(*hex)};
        artifact.format = ArchiveFormat::NpmTarball;
        std::optional<std::string> published_at;
        if (const auto t = packument->time.find(key); t != packument->time.end()) published_at = t->second;
        response.feed.releases.push_back(Release{product.id, std::move(*version), "", std::move(published_at), std::move(artifact)});
    }
    return response;
}

} // namespace feeds
} // namespace loa::updater
