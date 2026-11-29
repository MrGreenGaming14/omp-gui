#pragma once

// A fake GitHub/npm feed on localhost, a tar.gz builder and an Ed25519 signer.

#include <archive.h>
#include <archive_entry.h>
#include <httplib.h>
#include <openssl/evp.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <thread>

#include "loa/updater/updater.hpp"

namespace json = loa::runtime::json;

struct TempDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() / ("loa-upd-" + std::to_string(std::random_device{}()));
    TempDir() { std::filesystem::create_directories(path); }
    ~TempDir() { std::filesystem::remove_all(path); }
};

inline std::string hex(const unsigned char* p, std::size_t n) {
    std::string out;
    for (std::size_t i = 0; i < n; ++i) out += "0123456789abcdef"[p[i] >> 4], out += "0123456789abcdef"[p[i] & 15];
    return out;
}
inline std::string sha256(std::string_view bytes) {
    unsigned char h[32];
    EVP_Digest(bytes.data(), bytes.size(), h, nullptr, EVP_sha256(), nullptr);
    return hex(h, 32);
}
// The sha512 as hex, and as an npm `integrity` string (after an unrelated sha1 entry).
inline std::pair<std::string, std::string> sha512(std::string_view bytes) {
    unsigned char h[64], b64[89];
    EVP_Digest(bytes.data(), bytes.size(), h, nullptr, EVP_sha512(), nullptr);
    EVP_EncodeBlock(b64, h, 64);
    return {hex(h, 64), "sha1-AAAA sha512-" + std::string(reinterpret_cast<char*>(b64))};
}

// Entries are `{path, contents}`; contents starting with `->` make a symlink.
inline std::string tgz(const std::vector<std::pair<std::string, std::string>>& entries) {
    std::string bytes;
    auto* w = archive_write_new();
    archive_write_add_filter_gzip(w);
    archive_write_set_format_pax_restricted(w);
    archive_write_open(
        w, &bytes, nullptr,
        [](archive*, void* out, const void* data, std::size_t n) -> la_ssize_t {
            static_cast<std::string*>(out)->append(static_cast<const char*>(data), n);
            return static_cast<la_ssize_t>(n);
        },
        nullptr);
    for (const auto& [path, contents] : entries) {
        auto* e = archive_entry_new();
        const bool link = contents.starts_with("->");
        archive_entry_set_pathname(e, path.c_str());
        archive_entry_set_perm(e, 0755);
        archive_entry_set_filetype(e, link ? AE_IFLNK : AE_IFREG);
        if (link) archive_entry_set_symlink(e, contents.substr(2).c_str());
        archive_entry_set_size(e, link ? 0 : static_cast<la_int64_t>(contents.size()));
        archive_write_header(w, e);
        if (!link) archive_write_data(w, contents.data(), contents.size());
        archive_entry_free(e);
    }
    archive_write_close(w);
    archive_write_free(w);
    return bytes;
}

struct Signer {
    EVP_PKEY* key = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
    ~Signer() { EVP_PKEY_free(key); }
    std::string public_hex() const {
        unsigned char pub[32];
        std::size_t n = 32;
        EVP_PKEY_get_raw_public_key(key, pub, &n);
        return hex(pub, 32);
    }
    // The hex signature of the artifact's sha256.
    std::string sign(std::string_view artifact) const {
        unsigned char h[32], sig[64];
        EVP_Digest(artifact.data(), artifact.size(), h, nullptr, EVP_sha256(), nullptr);
        std::size_t n = 64;
        auto* ctx = EVP_MD_CTX_new();
        EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key);
        EVP_DigestSign(ctx, sig, &n, h, 32);
        EVP_MD_CTX_free(ctx);
        return hex(sig, 64);
    }
};

class FakeFeed {
  public:
    FakeFeed() {
        server_.Get(R"(/repos/acme/([^/]+)/releases)", [&](const auto& req, auto& res) { list(req, res, req.matches[1]); });
        server_.Get(R"(/npm/([^/]+))", [&](const auto& req, auto& res) { list(req, res, req.matches[1]); });
        server_.Get(R"(/files/([^/]+))", [&](const auto& req, auto& res) {
            std::lock_guard lock(mutex_);
            if (auto it = files_.find(req.matches[1]); it != files_.end()) res.set_content(it->second, "application/octet-stream");
            else res.status = 404;
        });
        base = "http://127.0.0.1:" + std::to_string(server_.bind_to_any_port("127.0.0.1"));
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~FakeFeed() {
        server_.stop();
        thread_.join();
    }
    std::string file(const std::string& name, std::string bytes) {
        std::lock_guard lock(mutex_);
        files_[name] = std::move(bytes);
        return base + "/files/" + name;
    }
    // A GitHub release with a `<repo>-<version>` asset (and extra assets).
    void release(const std::string& repo, const std::string& version, const std::string& notes, const std::string& bytes,
                 std::vector<std::pair<std::string, std::string>> extra = {}) {
        const auto name = repo + "-" + version;
        json::Array assets{json::Object{{"name", name}, {"browser_download_url", file(name, bytes)}, {"digest", "sha256:" + sha256(bytes)}}};
        for (const auto& [n, b] : extra) assets.emplace_back(json::Object{{"name", n}, {"browser_download_url", file(version + n, b)}});
        std::lock_guard lock(mutex_);
        if (!lists_[repo].as_array()) lists_[repo] = json::Array{};
        lists_[repo].as_array()->emplace_back(json::Object{{"tag_name", "v" + version}, {"body", notes}, {"assets", std::move(assets)}});
    }
    void npm(const std::string& package, const std::string& latest, const std::vector<std::pair<std::string, bool>>& versions) {
        json::Object entries;
        for (const auto& [v, deprecated] : versions) {
            json::Object item{{"dist", json::Object{{"tarball", file(package + "-" + v + ".tgz", "x")}, {"integrity", sha512("x").second}}}};
            if (deprecated) item.emplace_back("deprecated", "broken");
            entries.emplace_back(v, std::move(item));
        }
        std::lock_guard lock(mutex_);
        lists_[package] = json::Object{{"dist-tags", json::Object{{"latest", latest}}}, {"versions", std::move(entries)}};
    }
    std::string base;
    int not_modified = 0;

  private:
    void list(const httplib::Request& req, httplib::Response& res, const std::string& key) {
        std::lock_guard lock(mutex_);
        const std::string body = json::dump(lists_[key]), etag = "\"" + std::to_string(body.size()) + "\"";
        if (req.get_header_value("if-none-match") == etag) return ++not_modified, void(res.status = 304);
        res.set_header("etag", etag);
        res.set_content(body, "application/json");
    }
    httplib::Server server_;
    std::thread thread_;
    std::mutex mutex_;
    std::map<std::string, json::Value> lists_;
    std::map<std::string, std::string> files_;
};
