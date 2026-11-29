// Staging (download, verify, unpack), artifact signatures and version swaps.

#include <archive.h>
#include <archive_entry.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>

#include "util.hpp"

namespace loa::updater {

using namespace detail;
namespace stdfs = std::filesystem;

namespace {

constexpr std::uint64_t SIGNATURE_LIMIT = 64 * 1024;
constexpr std::uint64_t MAX_ARTIFACT_SIZE = 1024ull * 1024 * 1024;

std::error_code last_error() { return {errno, std::generic_category()}; }
Error unsafe(std::string_view entry, std::string_view reason) { return Error::unsafe_entry(entry, reason); }

using MdCtx = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
MdCtx digest(const EVP_MD* md) {
    MdCtx ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (ctx) EVP_DigestInit_ex(ctx.get(), md, nullptr);
    return ctx;
}
template <std::size_t N>
std::array<std::uint8_t, N> finish(const MdCtx& ctx) {
    std::array<std::uint8_t, N> out{};
    EVP_DigestFinal_ex(ctx.get(), out.data(), nullptr);
    return out;
}

// ---- unpacking: every entry, links included, stays inside the payload ----

// Rust `Path::components` of a `/`-separated path: a leading `/` is the root, empty parts and
// non-leading `.` vanish, a leading `.` is `CurDir`.
enum class Part { Root, CurDir, ParentDir, Normal };
std::vector<std::pair<Part, std::string>> components(std::string_view path) {
    std::vector<std::pair<Part, std::string>> out;
    if (path.starts_with('/')) out.emplace_back(Part::Root, "");
    bool first = true;
    for (std::size_t start = 0; start <= path.size();) {
        auto end = std::min(path.find('/', start), path.size());
        const auto part = path.substr(start, end - start);
        if (part == "..") out.emplace_back(Part::ParentDir, "");
        else if (part == ".") {
            if (first && !path.starts_with('/')) out.emplace_back(Part::CurDir, "");
        } else if (!part.empty()) {
            out.emplace_back(Part::Normal, std::string(part));
        }
        if (!part.empty() || start != 0) first = false;
        start = end + 1;
    }
    return out;
}

// The payload-relative path of an entry minus `strip` leading parts; none when nothing remains.
Result<std::optional<Path>> relative(std::string_view raw, std::size_t strip, std::string_view shown) {
    Path out;
    std::size_t index = 0;
    for (const auto& [kind, name] : components(raw)) {
        if (kind == Part::CurDir) continue;
        if (kind == Part::ParentDir) return std::unexpected(unsafe(shown, "path contains `..`"));
        if (kind == Part::Root) return std::unexpected(unsafe(shown, "absolute path"));
        if (index++ >= strip) out /= name;
    }
    if (out.empty()) return std::optional<Path>{};
    return std::optional<Path>{std::move(out)};
}

// Writes entries under `root`.
struct EntrySink {
    Path root;

    static Result<EntrySink> create(const Path& root) {
        if (::mkdir(root.c_str(), 0777) != 0) return std::unexpected(Error::io(root, last_error()));
        return EntrySink{root};
    }

    Result<Path> confine(const Path& rel, std::string_view shown) const {
        auto r = loa::runtime::fs::confine(root, rel);
        if (r) return std::move(*r);
        if (r.error().code() == loa::ErrorCode::permission_denied) return std::unexpected(unsafe(shown, "path leaves the payload"));
        return std::unexpected(Error::io(root / rel, r.error()));
    }

    Result<Path> dirs(const Path& rel, std::string_view shown) const {
        Path parent = root;
        for (const auto& part : rel) {
            parent /= part;
            struct stat st {};
            if (::lstat(parent.c_str(), &st) == 0) {
                if (S_ISLNK(st.st_mode)) return std::unexpected(unsafe(shown, "entry parent is a symlink"));
                continue;
            }
            if (errno == ENOENT) break;
            return std::unexpected(Error::io(parent, last_error()));
        }
        auto path = confine(rel, shown);
        if (!path) return path;
        std::error_code ec;
        stdfs::create_directories(*path, ec);
        if (ec) return std::unexpected(Error::io(*path, ec));
        return path;
    }

    // A fresh leaf at `rel`: parents made, an earlier file or link there removed.
    Result<Path> leaf(const Path& rel, std::string_view shown) const {
        const auto name = rel.filename();
        if (name.empty()) return std::unexpected(unsafe(shown, "no file name"));
        auto dir = dirs(rel.parent_path(), shown);
        if (!dir) return dir;
        Path dest = *dir / name;
        struct stat st {};
        if (::lstat(dest.c_str(), &st) == 0) {
            if (S_ISDIR(st.st_mode)) return std::unexpected(unsafe(shown, "replaces a directory"));
            if (::unlink(dest.c_str()) != 0) return std::unexpected(Error::io(dest, last_error()));
        }
        return dest;
    }

    // `read` fills a buffer and returns its length, 0 at the end, or an error.
    template <typename Read>
    Result<> file(const Path& rel, std::string_view shown, Read&& read, unsigned mode) const {
        auto dest = leaf(rel, shown);
        if (!dest) return std::unexpected(dest.error());
        const int fd = ::open(dest->c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0) return std::unexpected(Error::io(*dest, last_error()));
        const auto fail = [&](Error e) {
            ::close(fd);
            return std::unexpected(std::move(e));
        };
        std::vector<char> buf(64 * 1024);
        for (;;) {
            auto n = read(buf);
            if (!n) return fail(n.error());
            if (*n == 0) break;
            for (std::size_t off = 0; off < *n;) {
                const auto w = ::write(fd, buf.data() + off, *n - off);
                if (w < 0 && errno == EINTR) continue;
                if (w < 0) return fail(Error::io(*dest, last_error()));
                off += static_cast<std::size_t>(w);
            }
        }
        // Closed synced so no writable descriptor stays open once it may run.
        if (::fsync(fd) != 0) return fail(Error::io(*dest, last_error()));
        ::close(fd);
        if (::chmod(dest->c_str(), (mode & 0777) | 0600) != 0) return std::unexpected(Error::io(*dest, last_error()));
        return {};
    }

    // A relative link that may only climb before it descends, and never above the payload.
    Result<> symlink(const Path& rel, std::string_view target, std::string_view shown) const {
        const auto parent = rel.parent_path();
        auto depth = static_cast<std::size_t>(std::distance(parent.begin(), parent.end()));
        bool descended = false;
        for (const auto& [kind, _] : components(target)) {
            if (kind == Part::Root) return std::unexpected(unsafe(shown, "symlink target is absolute"));
            if (kind == Part::Normal) descended = true;
            if (kind != Part::ParentDir) continue;
            if (descended) return std::unexpected(unsafe(shown, "symlink target climbs after descending"));
            if (depth == 0) return std::unexpected(unsafe(shown, "symlink points outside the payload"));
            --depth;
        }
        if (target.empty()) return std::unexpected(unsafe(shown, "symlink without target"));
#if defined(_WIN32)
        return std::unexpected(unsafe(shown, "symlinks are unsupported here"));
#else
        auto dest = leaf(rel, shown);
        if (!dest) return std::unexpected(dest.error());
        if (::symlink(std::string(target).c_str(), dest->c_str()) != 0) return std::unexpected(Error::io(*dest, last_error()));
        return {};
#endif
    }

    Result<> hard_link(const Path& rel, const Path& target, std::string_view shown) const {
        auto source = confine(target, shown);
        if (!source) return std::unexpected(source.error());
        struct stat st {};
        if (::lstat(source->c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return std::unexpected(unsafe(shown, "hard link target is not a regular file"));
        auto dest = leaf(rel, shown);
        if (!dest) return std::unexpected(dest.error());
        if (::link(source->c_str(), dest->c_str()) != 0) return std::unexpected(Error::io(*dest, last_error()));
        return {};
    }
};

using Archive = std::unique_ptr<archive, decltype(&archive_read_free)>;

Result<Archive> open_archive(const Path& artifact, bool zip) {
    Archive a(archive_read_new(), &archive_read_free);
    if (zip) {
        archive_read_support_format_zip(a.get());
    } else {
        archive_read_support_filter_gzip(a.get());
        archive_read_support_format_tar(a.get());
    }
    if (archive_read_open_filename(a.get(), artifact.c_str(), 64 * 1024) != ARCHIVE_OK) {
        const int err = archive_errno(a.get());
        if (err == ENOENT || err == EACCES) return std::unexpected(Error::io(artifact, std::error_code(err, std::generic_category())));
        return std::unexpected(Error::archive(archive_error_string(a.get()) ? archive_error_string(a.get()) : "cannot open"));
    }
    return a;
}

Result<> entry(const EntrySink& sink, archive* a, archive_entry* entry, std::size_t strip, bool zip) {
    const char* raw_c = archive_entry_pathname(entry);
    const std::string raw = raw_c ? raw_c : "";
    auto rel = relative(raw, strip, raw);
    if (!rel) return std::unexpected(rel.error());
    if (!*rel) return {};
    const auto type = archive_entry_filetype(entry);
    if (const char* hardlink = archive_entry_hardlink(entry); hardlink && !zip) {
        auto target = relative(hardlink, strip, raw);
        if (!target) return std::unexpected(target.error());
        if (!*target) return std::unexpected(unsafe(raw, "hard link to the archive root"));
        return sink.hard_link(**rel, **target, raw);
    }
    if (type == AE_IFDIR) {
        if (auto res = sink.dirs(**rel, raw); !res) return std::unexpected(res.error());
        return {};
    }
    if (type == AE_IFLNK) {
        const char* target = archive_entry_symlink(entry);
        if (!target) return std::unexpected(unsafe(raw, "link without target"));
        return sink.symlink(**rel, target, raw);
    }
    if (type != AE_IFREG) return std::unexpected(unsafe(raw, "unsupported entry type"));
    const auto permissions = static_cast<unsigned>(archive_entry_perm(entry));
    const auto read = [&](std::vector<char>& buf) -> Result<std::size_t> {
        const auto n = archive_read_data(a, buf.data(), buf.size());
        if (n < 0) return std::unexpected(Error::archive(archive_error_string(a) ? archive_error_string(a) : "read failed"));
        return static_cast<std::size_t>(n);
    };
    return sink.file(**rel, raw, read, zip && permissions == 0 ? 0644u : permissions);
}

Result<> unpack_archive(const Path& artifact, const Path& payload, std::size_t strip, bool zip) {
    auto sink = EntrySink::create(payload);
    if (!sink) return std::unexpected(sink.error());
    auto opened = open_archive(artifact, zip);
    if (!opened) return std::unexpected(opened.error());
    archive* a = opened->get();
    archive_entry* e = nullptr;
    for (;;) {
        const int r = archive_read_next_header(a, &e);
        if (r == ARCHIVE_EOF) return {};
        if (r < ARCHIVE_WARN) return std::unexpected(Error::archive(archive_error_string(a) ? archive_error_string(a) : "read failed"));
        if (auto res = entry(*sink, a, e, strip, zip); !res) return res;
    }
}

// ---- staging ----

Result<> single_name(std::string_view name) {
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string_view::npos || name.find('\0') != std::string_view::npos)
        return std::unexpected(Error::bad_name(name));
    return {};
}

Result<std::optional<Staged>> read_staged(const Path& dir) {
    auto r = read_json<StagedManifest>(dir / std::string(MANIFEST_FILE), staged_manifest_from_json);
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Staged>{};
    return std::optional<Staged>{Staged{dir, std::move(**r)}};
}

// A `.staging-` temp directory in the product directory; removed unless kept.
struct StagingDir {
    Path path;
    bool kept = false;
    explicit StagingDir(Path p) : path(std::move(p)) {}
    StagingDir(const StagingDir&) = delete;
    ~StagingDir() {
        std::error_code ec;
        if (!kept) stdfs::remove_all(path, ec);
    }
};

struct Downloaded {
    std::uint64_t size = 0;
    std::string sha256;
    std::optional<std::string> sha512;
};

// Streams `url` into `dest`, hashing as it writes; fails once more than `limit` bytes arrive.
Result<Downloaded> download(const Http& client, const std::string& url, const Path& dest, std::uint64_t limit, bool sha512) {
    struct CloseFile {
        void operator()(FILE* f) const noexcept { std::fclose(f); }
    };
    std::unique_ptr<FILE, CloseFile> file(std::fopen(dest.c_str(), "wb"));
    if (!file) return std::unexpected(Error::io(dest, last_error()));
    auto h256 = digest(EVP_sha256());
    auto h512 = sha512 ? digest(EVP_sha512()) : MdCtx(nullptr, &EVP_MD_CTX_free);
    if (!h256 || (sha512 && !h512)) return std::unexpected(Error::archive("cannot create hash context"));
    Downloaded got;
    const auto on_head = [&](long status, const HttpHeaders&, std::optional<std::uint64_t> length) -> std::optional<Error> {
        if (status < 200 || status >= 300) return Error::status(url, status);
        if (length && *length > limit) return Error::too_large(url, limit);
        return std::nullopt;
    };
    const auto on_chunk = [&](std::span<const char> chunk) -> std::optional<Error> {
        if (chunk.size() > limit - got.size) return Error::too_large(url, limit);
        got.size += chunk.size();
        EVP_DigestUpdate(h256.get(), chunk.data(), chunk.size());
        if (h512) EVP_DigestUpdate(h512.get(), chunk.data(), chunk.size());
        if (std::fwrite(chunk.data(), 1, chunk.size(), file.get()) != chunk.size()) return Error::io(dest, last_error());
        return std::nullopt;
    };
    if (auto r = client.stream(url, {}, on_head, on_chunk); !r) return std::unexpected(r.error());
    if (std::fflush(file.get()) != 0 || ::fsync(::fileno(file.get())) != 0) return std::unexpected(Error::io(dest, last_error()));
    file.reset();
    got.sha256 = to_hex(finish<32>(h256));
    if (h512) got.sha512 = to_hex(finish<64>(h512));
    return got;
}

Result<> verify_download(const loa::settings::Artifact& artifact, const loa::settings::Checksum& checksum, const Downloaded& got) {
    if (artifact.size && *artifact.size != got.size) return std::unexpected(Error::mismatch("size", std::to_string(*artifact.size), std::to_string(got.size)));
    const bool sha512 = checksum.algorithm == loa::settings::Checksum::Algorithm::Sha512;
    const auto& actual = sha512 ? got.sha512.value_or("") : got.sha256;
    const auto same = std::ranges::equal(checksum.hex, actual, [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
    if (!same) return std::unexpected(Error::mismatch(sha512 ? "sha512" : "sha256", checksum.hex, actual));
    return {};
}

} // namespace

namespace unpack {

Result<> TarGz::unpack(const Path& artifact, const Path& payload) const { return unpack_archive(artifact, payload, strip, false); }
Result<> Zip::unpack(const Path& artifact, const Path& payload) const { return unpack_archive(artifact, payload, 0, true); }

Result<> Raw::unpack(const Path& artifact, const Path& payload) const {
    auto sink = EntrySink::create(payload);
    if (!sink) return std::unexpected(sink.error());
    const auto name = artifact.filename();
    if (name.empty()) return std::unexpected(Error::bad_name(artifact.string()));
    const int fd = ::open(artifact.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::unexpected(Error::io(artifact, last_error()));
    const auto read = [&](std::vector<char>& buf) -> Result<std::size_t> {
        for (;;) {
            const auto n = ::read(fd, buf.data(), buf.size());
            if (n >= 0) return static_cast<std::size_t>(n);
            if (errno != EINTR) return std::unexpected(Error::io(artifact, last_error()));
        }
    };
    auto r = sink->file(name, name.string(), read, 0755);
    ::close(fd);
    return r;
}

Result<> unpack(loa::settings::ArchiveFormat format, const Path& artifact, const Path& payload) {
    using F = loa::settings::ArchiveFormat;
    switch (format) {
        case F::TarGz: return TarGz{0}.unpack(artifact, payload);
        case F::NpmTarball: return TarGz{1}.unpack(artifact, payload);
        case F::Zip: return Zip{}.unpack(artifact, payload);
        case F::Raw: break;
    }
    return Raw{}.unpack(artifact, payload);
}

} // namespace unpack

Result<std::optional<Staged>> stage::staged(const Path& root, std::string_view product, const Version& version) {
    return read_staged(version_dir(root, product, version));
}

Result<Staged> Stager::stage(const Release& release) const {
    const auto unverifiable = [&](std::string_view what) { return std::unexpected(Error::unverifiable(release.product, release.version, what)); };
    if (!release.artifact) return unverifiable("artifact for this platform");
    const auto& artifact = *release.artifact;
    if (!artifact.checksum) return unverifiable("checksum");
    if (auto r = single_name(release.product); !r) return std::unexpected(r.error());
    if (auto r = single_name(artifact.name); !r) return std::unexpected(r.error());
    if (artifact.size && *artifact.size > MAX_ARTIFACT_SIZE) return std::unexpected(Error::too_large(artifact.url, MAX_ARTIFACT_SIZE));
    const auto final_dir = stage::version_dir(root_, release.product, release.version);
    auto already = read_staged(final_dir);
    if (!already) return std::unexpected(already.error());
    if (*already) return std::move(**already);
    std::error_code ec;
    if (stdfs::exists(final_dir, ec)) return std::unexpected(Error::unsafe_entry(final_dir.string(), "version directory exists without a staged manifest"));
    if (ec) return std::unexpected(Error::io(final_dir, ec));
    const auto product_dir = stage::product_dir(root_, release.product);
    stdfs::create_directories(product_dir, ec);
    if (ec) return std::unexpected(Error::io(product_dir, ec));
    std::string tmp_name = (product_dir / ".staging-XXXXXX").string();
    if (!::mkdtemp(tmp_name.data())) return std::unexpected(Error::io(product_dir, last_error()));
    StagingDir tmp(tmp_name);
    const auto artifact_dir = tmp.path / "artifact";
    if (::mkdir(artifact_dir.c_str(), 0777) != 0) return std::unexpected(Error::io(artifact_dir, last_error()));
    const auto artifact_path = artifact_dir / artifact.name;
    const bool sha512 = artifact.checksum->algorithm == loa::settings::Checksum::Algorithm::Sha512;
    auto got = download(client_, artifact.url, artifact_path, artifact.size.value_or(MAX_ARTIFACT_SIZE), sha512);
    if (!got) return std::unexpected(got.error());
    if (auto r = verify_download(artifact, *artifact.checksum, *got); !r) return std::unexpected(r.error());
    std::optional<std::string> signature_name;
    if (artifact.signature_url) {
        signature_name = artifact.name + ".sig";
        if (auto r = download(client_, *artifact.signature_url, artifact_dir / *signature_name, SIGNATURE_LIMIT, false); !r)
            return std::unexpected(r.error());
    }
    if (auto r = unpack::unpack(artifact.format, artifact_path, tmp.path / "payload"); !r) return std::unexpected(r.error());
    StagedManifest manifest{release.product, release.version, artifact.name, got->sha256, got->size, signature_name};
    if (auto r = write_json(tmp.path / std::string(MANIFEST_FILE), to_json(manifest)); !r) return std::unexpected(r.error());
    stdfs::rename(tmp.path, final_dir, ec);
    if (ec) {
        // Another stager may have finished the same version first.
        auto other = read_staged(final_dir);
        if (other && *other) return std::move(**other);
        return std::unexpected(Error::io(final_dir, ec));
    }
    tmp.kept = true;
    if (auto r = loa::runtime::fs::sync_dir(product_dir); !r) return std::unexpected(Error::io(product_dir, r.error()));
    return Staged{final_dir, std::move(manifest)};
}

// ---- signatures ----

std::string to_hex(std::span<const std::uint8_t> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const auto b : bytes) out += {digits[b >> 4], digits[b & 15]};
    return out;
}

std::optional<std::vector<std::uint8_t>> from_hex(std::string_view text) {
    const auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (text.size() % 2) return std::nullopt;
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = digit(text[i]), lo = digit(text[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<std::uint8_t>(hi << 4 | lo));
    }
    return out;
}

namespace signature {
namespace {

// Encodings of the small-order points of edwards25519 (curve25519-dalek's EIGHT_TORSION), sign bit
// cleared where the comparison masks it; the last two are noncanonical y values decompressing to torsion.
// Each row: the first bytes, the byte repeated up to byte 30, and byte 31.
struct SmallOrder {
    std::uint8_t head[16];
    std::uint8_t tail[16];
};
constexpr SmallOrder SMALL_ORDER[] = {
    {{0}, {0}},                                                                                          // y = 0 (order 4)
    {{1}, {0}},                                                                                          // 1 (order 1)
    {{0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4, 0x89, 0xf2, 0xef, 0x98, 0xf0},  // order 8
     {0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6, 0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc, 0x05}},
    {{0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b, 0x76, 0x0d, 0x10, 0x67, 0x0f},  // order 8
     {0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39, 0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03, 0x7a}},
};

bool has_small_order(const std::uint8_t* s) {
    for (const auto& point : SMALL_ORDER)
        if (std::memcmp(point.head, s, 16) == 0 && std::memcmp(point.tail, s + 16, 15) == 0 && point.tail[15] == (s[31] & 0x7f)) return true;
    // p-1 (order 2), p (=0, order 4), p+1 (=1, order 1): 0xec..0xee, then 0xff up to a final 0x7f.
    if (s[0] < 0xec || s[0] > 0xee || (s[31] & 0x7f) != 0x7f) return false;
    return std::all_of(s + 1, s + 31, [](std::uint8_t b) { return b == 0xff; });
}

} // namespace

Result<std::array<std::uint8_t, 32>> artifact_digest(const Path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::unexpected(Error::io(path, std::error_code(errno ? errno : ENOENT, std::generic_category())));
    auto ctx = digest(EVP_sha256());
    std::vector<char> buf(64 * 1024);
    while (file) {
        file.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        if (file.gcount() > 0) EVP_DigestUpdate(ctx.get(), buf.data(), static_cast<std::size_t>(file.gcount()));
    }
    if (file.bad()) return std::unexpected(Error::io(path, std::error_code(EIO, std::generic_category())));
    return finish<32>(ctx);
}

bool verify_strict(const VerifyingKey& key, std::span<const std::uint8_t> message, std::span<const std::uint8_t, 64> sig) {
    // dalek's verify_strict refuses small-order keys and R; OpenSSL checks the rest (canonical S).
    if (has_small_order(key.bytes.data()) || has_small_order(sig.data())) return false;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key.bytes.data(), key.bytes.size()), &EVP_PKEY_free);
    if (!pkey) return false;
    MdCtx ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1) return false;
    return EVP_DigestVerify(ctx.get(), sig.data(), sig.size(), message.data(), message.size()) == 1;
}

Result<> verify_staged(const Staged& staged, std::span<const VerifyingKey> trusted) {
    const auto artifact = staged.artifact();
    const auto signature = staged.signature();
    if (!signature) return std::unexpected(Error::unsigned_artifact(artifact));
    auto digest = artifact_digest(artifact);
    if (!digest) return std::unexpected(digest.error());
    const auto actual = to_hex(*digest);
    std::string expected = staged.manifest.sha256;
    std::ranges::transform(expected, expected.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (actual != expected) return std::unexpected(Error::mismatch("sha256", expected, actual));
    std::ifstream in(*signature, std::ios::binary);
    if (!in) {
        if (errno == ENOENT) return std::unexpected(Error::unsigned_artifact(artifact));
        return std::unexpected(Error::io(*signature, std::error_code(errno, std::generic_category())));
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (text.ends_with('\n') || text.ends_with('\r')) text.pop_back();
    const auto bytes = from_hex(text);
    if (!bytes) return std::unexpected(Error::signature("malformed signature: invalid hex"));
    if (bytes->size() != 64) return std::unexpected(Error::signature("signature has " + std::to_string(bytes->size()) + " bytes, expected 64"));
    const std::span<const std::uint8_t, 64> sig(bytes->data(), 64);
    for (const auto& key : trusted)
        if (verify_strict(key, *digest, sig)) return {};
    return std::unexpected(Error::signature(artifact.string() + " is not signed by a trusted key"));
}

Result<VerifyingKey> parse_public_key(std::string_view key_hex) {
    const auto start = key_hex.find_first_not_of(" \t\n\r");
    key_hex = start == std::string_view::npos ? std::string_view{} : key_hex.substr(start, key_hex.find_last_not_of(" \t\n\r") - start + 1);
    const auto bytes = from_hex(key_hex);
    if (!bytes) return std::unexpected(Error::signature("invalid public key: invalid hex"));
    if (bytes->size() != 32) return std::unexpected(Error::signature("invalid public key: " + std::to_string(bytes->size()) + " bytes, expected 32"));
    VerifyingKey key;
    std::ranges::copy(*bytes, key.bytes.begin());
    return key;
}

} // namespace signature

// ---- swapping ----

Result<std::optional<loa::settings::Active>> Swapper::active(std::string_view product) const {
    return read_json<loa::settings::Active>(stage::product_dir(root, product) / "active.json", [](const Json& v) -> Decoded<loa::settings::Active> {
        auto decoded = loa::settings::from_json<loa::settings::Active>(v);
        if (!decoded) return std::unexpected(decoded.error().message());
        return std::move(*decoded);
    });
}

Result<Staged> Swapper::verified(std::string_view product, const Version& version, std::optional<std::span<const VerifyingKey>> trusted) const {
    auto found = stage::staged(root, product, version);
    if (!found) return std::unexpected(found.error());
    if (!*found || (**found).manifest.product != product || (**found).manifest.version != version)
        return std::unexpected(Error::not_staged(product, version));
    if (trusted || product == app_product)
        if (auto r = signature::verify_staged(**found, trusted.value_or(std::span<const VerifyingKey>{})); !r) return std::unexpected(r.error());
    return std::move(**found);
}

Result<SwapOutcome> Swapper::try_swap(std::string_view product, const Version& to, std::optional<std::span<const VerifyingKey>> trusted,
                                     const Activity& activity) const {
    if (activity.turn_running()) return SwapOutcome::deferred();
    auto old = active(product);
    if (!old) return std::unexpected(old.error());
    if (*old && (**old).current == to) return SwapOutcome::already_active();
    if (auto valid = verified(product, to, trusted); !valid) return std::unexpected(valid.error());
    std::optional<Version> from;
    if (*old) from = (**old).current;
    const loa::settings::Active next{to, from};
    if (auto r = write_json(stage::product_dir(root, product) / "active.json", loa::settings::to_json(next)); !r) return std::unexpected(r.error());
    prune(product, next);
    return SwapOutcome::swapped(std::move(from), to);
}

Result<SwapOutcome> Swapper::rollback(std::string_view product, std::optional<std::span<const VerifyingKey>> trusted, const Activity& activity) const {
    if (activity.turn_running()) return SwapOutcome::deferred();
    auto current = active(product);
    if (!current) return std::unexpected(current.error());
    if (!*current || !(**current).previous) return std::unexpected(Error::no_previous(product));
    const auto previous = *(**current).previous;
    if (auto valid = verified(product, previous, trusted); !valid) return std::unexpected(valid.error());
    const auto from = (**current).current;
    const auto path = stage::product_dir(root, product) / "active.json";
    if (auto r = write_json(path, loa::settings::to_json(loa::settings::Active{previous, from})); !r) return std::unexpected(r.error());
    return SwapOutcome::swapped(from, previous);
}

void Swapper::prune(std::string_view product, const loa::settings::Active& active) const {
    if (!active.previous) return;
    std::error_code ec;
    std::vector<std::pair<Version, Path>> older;
    for (stdfs::directory_iterator it(stage::product_dir(root, product), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec) || ec) {
            ec.clear();
            continue;
        }
        auto v = Version::parse(it->path().filename().string());
        if (v && *v < *active.previous && *v < active.current) older.emplace_back(std::move(*v), it->path());
    }
    std::ranges::sort(older, [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t i = keep; i < older.size(); ++i) {
        stdfs::remove_all(older[i].second, ec);
        ec.clear(); // Rust warns but does not fail a successful swap on a pruning error.
    }
}

} // namespace loa::updater
