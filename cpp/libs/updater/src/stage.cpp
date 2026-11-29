// Staging: download with checksums, safe archive unpack, Ed25519 signatures, active.json swaps.

#include <algorithm>
#include <charconv>
#include <cstring>
#include <random>
#include <fstream>

#include <archive.h>
#include <archive_entry.h>
#include <openssl/evp.h>

#include "loa/runtime/fs.hpp"
#include "net.hpp"

namespace loa::updater {
namespace fs = std::filesystem;

namespace {
constexpr std::uint64_t SIGNATURE_LIMIT = 64 * 1024;
constexpr std::uint64_t MAX_ARTIFACT_SIZE = 1024ull * 1024 * 1024;

std::unexpected<Error> unsafe(std::string_view entry, std::string_view why) {
    return fail(Errc::permission_denied, "archive entry \"" + std::string(entry) + "\" rejected: " + std::string(why));
}
std::unexpected<Error> io(const Path& p, const std::error_code& ec) { return fail(Errc::io, p.string() + ": " + ec.message()); }

using MdCtx = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
MdCtx digest(const EVP_MD* md) {
    MdCtx ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (ctx) EVP_DigestInit_ex(ctx.get(), md, nullptr);
    return ctx;
}
std::string finish_hex(const MdCtx& ctx) {
    std::uint8_t out[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    EVP_DigestFinal_ex(ctx.get(), out, &n);
    return to_hex(std::span(out, n));
}

// `raw` as a relative path below the payload, dropping `strip` leading parts; none for the root itself.
Result<std::optional<Path>> relative(std::string_view raw, std::size_t strip) {
    if (raw.starts_with('/')) return unsafe(raw, "absolute path");
    Path out;
    std::size_t index = 0;
    for (const auto& part : Path(std::string(raw))) {
        if (part == "..") return unsafe(raw, "path contains `..`");
        if (part.empty() || part == "." ) continue;
        if (part.has_root_name() || part.has_root_directory()) return unsafe(raw, "absolute path");
        if (index++ >= strip) out /= part;
    }
    return out.empty() ? std::optional<Path>() : std::optional(out);
}

// Where an entry may be written: no symlinked parents, nothing outside `root`.
Result<Path> leaf(const Path& root, const Path& rel, std::string_view shown, bool dir = false) {
    Path at = root;
    for (const auto& part : dir ? rel : rel.parent_path()) {
        at /= part;
        std::error_code ec;
        if (fs::is_symlink(fs::symlink_status(at, ec))) return unsafe(shown, "entry parent is a symlink");
    }
    auto dest = runtime::fs::confine(root, rel);
    if (!dest) return unsafe(shown, "path leaves the payload");
    std::error_code ec;
    fs::create_directories(dir ? *dest : dest->parent_path(), ec);
    if (ec) return io(*dest, ec);
    if (dir) return *dest;
    auto status = fs::symlink_status(*dest, ec);
    if (fs::is_directory(status)) return unsafe(shown, "replaces a directory");
    if (fs::exists(status)) fs::remove(*dest, ec);
    return *dest;
}

Result<> write_file(const Path& dest, std::span<const char> first, archive* a, unsigned mode) {
    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    out.write(first.data(), static_cast<std::streamsize>(first.size()));
    for (char buf[64 * 1024]; a;) {
        auto n = archive_read_data(a, buf, sizeof buf);
        if (n < 0) return fail(Errc::corrupt, std::string("archive: ") + (archive_error_string(a) ? archive_error_string(a) : "read failed"));
        if (n == 0) break;
        out.write(buf, n);
    }
    out.close();
    if (!out) return fail(Errc::io, dest.string() + ": write failed");
    std::error_code ec;
    fs::permissions(dest, static_cast<fs::perms>((mode & 0777) | 0600), ec);
    if (ec) return io(dest, ec);
    return {};
}

// A symlink whose target stays inside the payload.
Result<> write_symlink(const Path& root, const Path& rel, std::string_view target, std::string_view shown) {
    if (target.empty()) return unsafe(shown, "symlink without target");
    if (target.starts_with('/')) return unsafe(shown, "symlink target is absolute");
    auto depth = static_cast<std::ptrdiff_t>(std::distance(rel.parent_path().begin(), rel.parent_path().end()));
    bool descended = false;
    for (const auto& part : Path(std::string(target))) {
        if (part == "..") {
            if (descended) return unsafe(shown, "symlink target climbs after descending");
            if (--depth < 0) return unsafe(shown, "symlink points outside the payload");
        } else if (part != "." && !part.empty()) {
            descended = true;
        }
    }
#if defined(_WIN32)
    (void)root;
    return unsafe(shown, "symlinks are unsupported here");
#else
    auto dest = leaf(root, rel, shown);
    if (!dest) return std::unexpected(dest.error());
    std::error_code ec;
    fs::create_symlink(std::string(target), *dest, ec);
    if (ec) return io(*dest, ec);
    return {};
#endif
}

Result<> unpack_entry(const Path& root, archive* a, archive_entry* e, std::size_t strip, bool zip) {
    const std::string raw = archive_entry_pathname(e) ? archive_entry_pathname(e) : "";
    auto rel = relative(raw, strip);
    if (!rel) return std::unexpected(rel.error());
    if (!*rel) return {};
    if (const char* hard = archive_entry_hardlink(e); hard && !zip) {
        auto target = relative(hard, strip);
        if (!target) return std::unexpected(target.error());
        auto source = *target ? runtime::fs::confine(root, **target) : fail(Errc::invalid_argument, "");
        if (!source || !fs::is_regular_file(fs::symlink_status(*source))) return unsafe(raw, "hard link target is not a regular file");
        auto dest = leaf(root, **rel, raw);
        if (!dest) return std::unexpected(dest.error());
        std::error_code ec;
        fs::create_hard_link(*source, *dest, ec);
        if (ec) return io(*dest, ec);
        return {};
    }
    switch (archive_entry_filetype(e)) {
    case AE_IFDIR: {
        auto dest = leaf(root, **rel, raw, true);
        return dest ? Result<>() : std::unexpected(dest.error());
    }
    case AE_IFLNK:
        if (!archive_entry_symlink(e)) return unsafe(raw, "link without target");
        return write_symlink(root, **rel, archive_entry_symlink(e), raw);
    case AE_IFREG: {
        auto dest = leaf(root, **rel, raw);
        if (!dest) return std::unexpected(dest.error());
        auto perm = static_cast<unsigned>(archive_entry_perm(e));
        return write_file(*dest, {}, a, zip && perm == 0 ? 0644u : perm);
    }
    default: return unsafe(raw, "unsupported entry type");
    }
}

std::unexpected<Error> archive_fail(archive* a) {
    return fail(Errc::corrupt, std::string("archive: ") + (archive_error_string(a) ? archive_error_string(a) : "read failed"));
}

Result<std::optional<Staged>> read_staged(const Path& dir) {
    auto bytes = runtime::fs::read_optional(dir / std::string(MANIFEST_FILE));
    if (!bytes) return std::unexpected(bytes.error());
    if (!*bytes) return std::optional<Staged>();
    auto value = json::parse(**bytes);
    auto manifest = value ? settings::from_json<StagedManifest>(*value) : std::unexpected(value.error());
    if (!manifest) return fail(Errc::corrupt, (dir / std::string(MANIFEST_FILE)).string() + " is not valid: " + manifest.error().msg);
    return std::optional(Staged{dir, std::move(*manifest)});
}

struct Downloaded {
    std::uint64_t size = 0;
    std::string sha256, sha512;
};
Result<Downloaded> download(const std::string& url, const Path& dest, std::uint64_t limit) {
    std::ofstream file(dest, std::ios::binary | std::ios::trunc);
    if (!file) return fail(Errc::io, dest.string() + ": cannot create");
    auto h256 = digest(EVP_sha256()), h512 = digest(EVP_sha512());
    Downloaded got;
    auto on_head = [&](long status, const Headers&, std::optional<std::uint64_t> length) -> std::optional<Error> {
        if (status < 200 || status >= 300) return Error(Errc::rejected, url + " answered HTTP " + std::to_string(status));
        if (length && *length > limit) return Error(Errc::invalid_argument, url + " sent more than " + std::to_string(limit) + " bytes");
        return std::nullopt;
    };
    auto on_chunk = [&](std::span<const char> chunk) -> std::optional<Error> {
        if (chunk.size() > limit - got.size) return Error(Errc::invalid_argument, url + " sent more than " + std::to_string(limit) + " bytes");
        got.size += chunk.size();
        EVP_DigestUpdate(h256.get(), chunk.data(), chunk.size());
        EVP_DigestUpdate(h512.get(), chunk.data(), chunk.size());
        if (!file.write(chunk.data(), static_cast<std::streamsize>(chunk.size()))) return Error(Errc::io, dest.string() + ": write failed");
        return std::nullopt;
    };
    if (auto r = http_stream(url, {}, on_head, on_chunk); !r) return std::unexpected(r.error());
    file.close();
    if (!file) return fail(Errc::io, dest.string() + ": write failed");
    got.sha256 = finish_hex(h256), got.sha512 = finish_hex(h512);
    return got;
}

bool single_name(std::string_view n) { return !n.empty() && n != "." && n != ".." && n.find_first_of(std::string_view("/\\\0", 3)) == n.npos; }
} // namespace

Result<> unpack(ArchiveFormat format, const Path& artifact, const Path& payload) {
    std::error_code ec;
    if (!fs::create_directory(payload, ec)) return ec ? io(payload, ec) : fail(Errc::already_exists, payload.string() + " exists");
    if (format == ArchiveFormat::Raw) {
        const auto name = artifact.filename();
        std::ifstream in(artifact, std::ios::binary);
        if (name.empty() || !in) return fail(Errc::io, artifact.string() + ": cannot read");
        std::string bytes((std::istreambuf_iterator<char>(in)), {});
        return write_file(payload / name, bytes, nullptr, 0755);
    }
    const bool zip = format == ArchiveFormat::Zip;
    std::unique_ptr<archive, decltype(&archive_read_free)> a(archive_read_new(), &archive_read_free);
    if (zip) archive_read_support_format_zip(a.get());
    else archive_read_support_filter_gzip(a.get()), archive_read_support_format_tar(a.get());
    if (archive_read_open_filename(a.get(), artifact.string().c_str(), 64 * 1024) != ARCHIVE_OK) return archive_fail(a.get());
    for (archive_entry* e = nullptr;;) {
        const int r = archive_read_next_header(a.get(), &e);
        if (r == ARCHIVE_EOF) return {};
        if (r < ARCHIVE_WARN) return archive_fail(a.get());
        if (auto ok = unpack_entry(payload, a.get(), e, format == ArchiveFormat::NpmTarball ? 1 : 0, zip); !ok) return ok;
    }
}

Result<std::optional<Staged>> staged(const Path& root, std::string_view product, const Version& version) {
    return read_staged(root / "versions" / std::string(product) / version.to_string());
}

Result<Staged> stage(const Path& root, const Release& release) {
    const std::string what = release.product + " " + release.version.to_string();
    if (!release.artifact) return fail(Errc::not_found, what + " has no artifact for this platform; refusing to install it");
    const auto& art = *release.artifact;
    if (!art.checksum) return fail(Errc::auth, what + " has no checksum; refusing to install it");
    if (!single_name(release.product) || !single_name(art.name)) return fail(Errc::invalid_argument, "\"" + art.name + "\" is not a single file name");
    if (art.size && *art.size > MAX_ARTIFACT_SIZE) return fail(Errc::invalid_argument, art.url + " is larger than the artifact limit");
    const auto product_dir = root / "versions" / release.product, final_dir = product_dir / release.version.to_string();
    if (auto already = read_staged(final_dir); !already || *already) return already ? std::move(**already) : Result<Staged>(std::unexpected(already.error()));
    std::error_code ec;
    if (fs::exists(final_dir, ec)) return fail(Errc::conflict, final_dir.string() + " exists without a staged manifest");
    fs::create_directories(product_dir, ec);
    if (ec) return io(product_dir, ec);
    const Path tmp = product_dir / (".staging-" + release.version.to_string() + "-" + std::to_string(std::random_device{}()));
    struct Cleanup {
        Path p;
        bool keep = false;
        ~Cleanup() {
            std::error_code e;
            if (!keep) fs::remove_all(p, e);
        }
    } cleanup{tmp};
    fs::create_directories(tmp / "artifact", ec);
    if (ec) return io(tmp, ec);
    const auto artifact_path = tmp / "artifact" / art.name;
    auto got = download(art.url, artifact_path, art.size.value_or(MAX_ARTIFACT_SIZE));
    if (!got) return std::unexpected(got.error());
    if (art.size && *art.size != got->size)
        return fail(Errc::corrupt, "artifact size mismatch: expected " + std::to_string(*art.size) + ", got " + std::to_string(got->size));
    const bool sha512 = art.checksum->algorithm == Checksum::Algorithm::Sha512;
    const auto& actual = sha512 ? got->sha512 : got->sha256;
    if (!std::ranges::equal(art.checksum->hex, actual, [](unsigned char a, unsigned char b) { return std::tolower(a) == b; }))
        return fail(Errc::corrupt, std::string("artifact ") + (sha512 ? "sha512" : "sha256") + " mismatch: expected " + art.checksum->hex + ", got " + actual);
    std::optional<std::string> sig_name;
    if (art.signature_url) {
        sig_name = art.name + ".sig";
        if (auto r = download(*art.signature_url, tmp / "artifact" / *sig_name, SIGNATURE_LIMIT); !r) return std::unexpected(r.error());
    }
    if (auto r = unpack(art.format, artifact_path, tmp / "payload"); !r) return std::unexpected(r.error());
    StagedManifest manifest{release.product, release.version, art.name, got->sha256, got->size, sig_name};
    if (auto r = runtime::fs::write_json_atomic(tmp / std::string(MANIFEST_FILE), settings::to_json(manifest)); !r) return std::unexpected(r.error());
    fs::rename(tmp, final_dir, ec);
    if (ec) {
        auto other = read_staged(final_dir); // a concurrent stage won
        if (other && *other) return std::move(**other);
        return io(final_dir, ec);
    }
    cleanup.keep = true;
    if (auto r = runtime::fs::sync_dir(product_dir); !r) return std::unexpected(r.error());
    return Staged{final_dir, std::move(manifest)};
}

std::string to_hex(std::span<const std::uint8_t> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (auto b : bytes) out += {digits[b >> 4], digits[b & 15]};
    return out;
}

std::optional<std::vector<std::uint8_t>> from_hex(std::string_view text) {
    if (text.size() % 2) return std::nullopt;
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i < text.size(); i += 2) {
        std::uint8_t b = 0;
        if (std::from_chars(text.data() + i, text.data() + i + 2, b, 16).ptr != text.data() + i + 2) return std::nullopt;
        out.push_back(b);
    }
    return out;
}

// ---- signatures ----

namespace {
// The small-order Edwards points (and their non-canonical forms) `verify_strict` refuses.
bool small_order(const std::uint8_t* s) {
    static constexpr std::uint8_t POINTS[4][32] = {
        {0},
        {1},
        {0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4, 0x89, 0xf2, 0xef, 0x98, 0xf0,
         0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6, 0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc, 0x05},
        {0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b, 0x76, 0x0d, 0x10, 0x67, 0x0f,
         0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39, 0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03, 0x7a},
    };
    for (const auto& p : POINTS)
        if (std::memcmp(p, s, 31) == 0 && p[31] == (s[31] & 0x7f)) return true;
    return s[0] >= 0xec && s[0] <= 0xee && (s[31] & 0x7f) == 0x7f && std::all_of(s + 1, s + 31, [](std::uint8_t b) { return b == 0xff; });
}
} // namespace

Result<VerifyingKey> parse_public_key(std::string_view key_hex) {
    auto b = key_hex.find_first_not_of(" \t\r\n");
    key_hex = b == key_hex.npos ? std::string_view() : key_hex.substr(b, key_hex.find_last_not_of(" \t\r\n") - b + 1);
    auto bytes = from_hex(key_hex);
    if (!bytes || bytes->size() != 32) return fail(Errc::invalid_argument, "invalid public key: expected 32 hex-encoded bytes");
    VerifyingKey key;
    std::ranges::copy(*bytes, key.bytes.begin());
    return key;
}

bool verify_strict(const VerifyingKey& key, std::span<const std::uint8_t> message, std::span<const std::uint8_t, 64> sig) {
    if (small_order(key.bytes.data()) || small_order(sig.data())) return false;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key.bytes.data(), 32), &EVP_PKEY_free);
    MdCtx ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    return pkey && ctx && EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, pkey.get()) == 1 &&
           EVP_DigestVerify(ctx.get(), sig.data(), sig.size(), message.data(), message.size()) == 1;
}

Result<> verify_staged(const Staged& staged, std::span<const VerifyingKey> trusted) {
    const auto artifact = staged.artifact();
    const auto unsigned_ = fail(Errc::auth, "signature check failed: " + artifact.string() + " has no signature");
    if (!staged.signature()) return unsigned_;
    std::ifstream in(artifact, std::ios::binary);
    if (!in) return fail(Errc::io, artifact.string() + ": cannot read");
    auto ctx = digest(EVP_sha256());
    for (char buf[64 * 1024]; in.read(buf, sizeof buf) || in.gcount() > 0;) EVP_DigestUpdate(ctx.get(), buf, static_cast<std::size_t>(in.gcount()));
    const auto actual = finish_hex(ctx);
    if (actual != staged.manifest.sha256) return fail(Errc::corrupt, "artifact sha256 mismatch: expected " + staged.manifest.sha256 + ", got " + actual);
    auto text = runtime::fs::read_optional(*staged.signature());
    if (!text || !*text) return unsigned_;
    while ((*text)->ends_with('\n') || (*text)->ends_with('\r')) (*text)->pop_back();
    const auto sig = from_hex(**text);
    if (!sig || sig->size() != 64) return fail(Errc::rejected, "signature check failed: malformed signature");
    const auto hash = *from_hex(actual);
    for (const auto& key : trusted)
        if (verify_strict(key, hash, std::span<const std::uint8_t, 64>(sig->data(), 64))) return {};
    return fail(Errc::rejected, "signature check failed: " + artifact.string() + " is not signed by a trusted key");
}

// ---- swapping ----

Result<std::optional<Active>> active(const Path& root, std::string_view product) {
    const auto path = root / "versions" / std::string(product) / "active.json";
    auto bytes = runtime::fs::read_optional(path);
    if (!bytes) return std::unexpected(bytes.error());
    if (!*bytes) return std::optional<Active>();
    auto value = json::parse(**bytes);
    auto a = value ? settings::from_json<Active>(*value) : std::unexpected(value.error());
    if (!a) return fail(Errc::corrupt, path.string() + " is not valid: " + a.error().msg);
    return std::optional(*a);
}

namespace {
Result<> write_active(const Path& root, std::string_view product, const Active& a) {
    return runtime::fs::write_json_atomic(root / "versions" / std::string(product) / "active.json", settings::to_json(a));
}
Result<> verified(const Path& root, std::string_view product, const Version& v, std::span<const VerifyingKey> trusted, bool require) {
    auto found = staged(root, product, v);
    if (!found) return std::unexpected(found.error());
    if (!*found || (*found)->manifest.product != product || (*found)->manifest.version != v)
        return fail(Errc::not_found, std::string(product) + " " + v.to_string() + " is not staged yet");
    return require || !trusted.empty() ? verify_staged(**found, trusted) : Result<>();
}
} // namespace

Result<SwapOutcome> swap(const Path& root, std::string_view product, const Version& to, std::span<const VerifyingKey> trusted, bool require,
                         const TurnGate& turns) {
    if (turns.running()) return SwapOutcome{};
    auto old = active(root, product);
    if (!old) return std::unexpected(old.error());
    if (*old && (*old)->current == to) return SwapOutcome{SwapOutcome::Type::AlreadyActive};
    if (auto ok = verified(root, product, to, trusted, require); !ok) return std::unexpected(ok.error());
    const Active next{to, *old ? std::optional((*old)->current) : std::nullopt};
    if (auto ok = write_active(root, product, next); !ok) return std::unexpected(ok.error());
    // Versions older than both the previous and current one are removed.
    std::error_code ec;
    for (fs::directory_iterator it(root / "versions" / std::string(product), ec), end; next.previous && !ec && it != end; it.increment(ec)) {
        auto v = Version::parse(it->path().filename().string());
        std::error_code ignore;
        if (v && *v < *next.previous && *v < next.current) fs::remove_all(it->path(), ignore);
    }
    return SwapOutcome{SwapOutcome::Type::Swapped, next.previous, to};
}

Result<SwapOutcome> rollback(const Path& root, std::string_view product, std::span<const VerifyingKey> trusted, bool require, const TurnGate& turns) {
    if (turns.running()) return SwapOutcome{};
    auto current = active(root, product);
    if (!current) return std::unexpected(current.error());
    if (!*current || !(*current)->previous) return fail(Errc::not_found, std::string(product) + " has no previous version to roll back to");
    const Active back{*(*current)->previous, (*current)->current};
    if (auto ok = verified(root, product, back.current, trusted, require); !ok) return std::unexpected(ok.error());
    if (auto ok = write_active(root, product, back); !ok) return std::unexpected(ok.error());
    return SwapOutcome{SwapOutcome::Type::Swapped, back.previous, back.current};
}

} // namespace loa::updater
