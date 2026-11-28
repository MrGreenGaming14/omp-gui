// Re-hashes every file listed in MANIFEST.md and compares length and sha256,
// checks MANIFEST lists exactly the fixture files, and runs the pinned SQL.

#include <doctest/doctest.h>
#include <openssl/evp.h>
#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct Entry {
    std::string path;
    std::uint64_t length = 0;
    std::string sha256;
};

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t`");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t`");
    return s.substr(b, e - b + 1);
}

// Rows look like `| path | length | sha256 | rust sha |`; the header and the
// separator row are skipped because their length cell is not a number.
std::vector<Entry> read_manifest(const std::filesystem::path& file) {
    std::ifstream in(file);
    REQUIRE(in);
    std::vector<Entry> out;
    for (std::string line; std::getline(in, line);) {
        if (!line.starts_with("|")) continue;
        std::vector<std::string> cells;
        std::stringstream row(line.substr(1));
        for (std::string cell; std::getline(row, cell, '|');) cells.push_back(trim(cell));
        if (cells.size() < 3 || cells[1].empty() || cells[1].find_first_not_of("0123456789") != std::string::npos)
            continue;
        out.push_back({cells[0], std::stoull(cells[1]), cells[2]});
    }
    return out;
}

std::string sha256_hex(const std::string& bytes) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    REQUIRE(ctx);
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    REQUIRE(EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) == 1);
    REQUIRE(EVP_DigestUpdate(ctx.get(), bytes.data(), bytes.size()) == 1);
    REQUIRE(EVP_DigestFinal_ex(ctx.get(), digest, &len) == 1);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < len; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 0xf];
    }
    return out;
}

std::string slurp(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    REQUIRE(in);
    return {std::istreambuf_iterator<char>(in), {}};
}

}  // namespace

TEST_CASE("every MANIFEST entry matches its length and sha256") {
    const std::filesystem::path root = LOA_GOLDEN_DIR;
    const auto entries = read_manifest(root / "MANIFEST.md");
    REQUIRE(entries.size() >= 10);
    for (const auto& e : entries) {
        CAPTURE(e.path);
        std::ifstream in(root / e.path, std::ios::binary);
        REQUIRE(in);
        const std::string bytes{std::istreambuf_iterator<char>(in), {}};
        CHECK(bytes.size() == e.length);
        CHECK(sha256_hex(bytes) == e.sha256);
    }
}

// Rows under `../../libs/harness/tests/fixtures/` pin the Rust harness fixtures where the harness tests read them.
constexpr std::string_view HARNESS_FIXTURES = "../../libs/harness/tests/fixtures";

static std::set<std::string> files_under(const std::filesystem::path& root, const std::filesystem::path& dir) {
    std::set<std::string> out;
    for (const auto& f : std::filesystem::recursive_directory_iterator(dir)) {
        if (f.is_regular_file()) out.insert(f.path().lexically_relative(root).generic_string());
    }
    return out;
}

TEST_CASE("MANIFEST lists every fixture file exactly once") {
    const std::filesystem::path root = LOA_GOLDEN_DIR;
    // Harness files next to the fixtures, not fixtures themselves.
    const std::set<std::string> harness{"CMakeLists.txt", "MANIFEST.md", "README.md", "golden_test.cpp"};
    std::set<std::string> listed, listed_harness;
    for (const auto& e : read_manifest(root / "MANIFEST.md")) {
        CAPTURE(e.path);
        CHECK(listed.insert(e.path).second);
        if (e.path.starts_with(HARNESS_FIXTURES)) listed_harness.insert(e.path);
    }
    std::erase_if(listed, [](const std::string& p) { return p.starts_with(HARNESS_FIXTURES); });
    std::set<std::string> on_disk;
    for (const auto& rel : files_under(root, root))
        if (!harness.contains(rel)) on_disk.insert(rel);
    CHECK(listed == on_disk);
    CHECK(listed_harness == files_under(root, root / HARNESS_FIXTURES));
}

TEST_CASE("remote_audit SQL executes and sqlite stores the Rust statements") {
    const std::string schema = slurp(std::filesystem::path(LOA_GOLDEN_DIR) / "remote/remote_audit.sql");
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(":memory:", &raw) == SQLITE_OK);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, &sqlite3_close);
    REQUIRE(sqlite3_exec(db.get(), schema.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);

    // sqlite_master keeps each statement's text minus `IF NOT EXISTS` and the `;`.
    std::vector<std::string> expected;
    std::stringstream statements(schema);
    for (std::string s; std::getline(statements, s, ';');) {
        s = s.substr(s.find_first_not_of('\n'));
        if (const auto at = s.find(" IF NOT EXISTS"); at != std::string::npos) s.erase(at, 14);
        expected.push_back(s);
    }
    REQUIRE(expected.size() == 3);

    sqlite3_stmt* raw_stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(db.get(), "SELECT sql FROM sqlite_master WHERE tbl_name = 'remote_audit' ORDER BY rowid", -1,
                               &raw_stmt, nullptr) == SQLITE_OK);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw_stmt, &sqlite3_finalize);
    std::vector<std::string> stored;
    while (sqlite3_step(stmt.get()) == SQLITE_ROW)
        stored.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), 0)));
    CHECK(stored == expected);
}

TEST_CASE("every p2p frame is a big-endian length prefix and one non-empty message of at most 1 MiB") {
    const std::filesystem::path dir = std::filesystem::path(LOA_GOLDEN_DIR) / "p2p";
    std::size_t frames = 0;
    for (const auto& file : std::filesystem::directory_iterator(dir)) {
        if (file.path().extension() != ".bin") continue;
        CAPTURE(file.path().filename().string());
        const auto bytes = slurp(file.path());
        REQUIRE(bytes.size() > 4);
        const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
        const std::uint32_t len = (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
        CHECK(len == bytes.size() - 4);
        CHECK(len <= 1024u * 1024u);
        ++frames;
    }
    for (const char* body : {"hello", "presence", "grant-delivery", "grant-renewal", "grant-renewal-result", "grant-revocation", "ack"})
        CHECK(std::filesystem::exists(dir / (std::string("control-") + body + ".bin")));
    for (const char* body : {"subscribe", "update", "drive", "challenge", "present", "list-sessions", "session-list", "seed",
                             "drive-result", "prompt", "ack", "answer"})
        CHECK(std::filesystem::exists(dir / (std::string("frame-") + body + ".bin")));
    CHECK(frames >= 19 + 5);
    CHECK(slurp(dir / "labels.txt") == "omp/control/1\nomp/session/1\nomp/folder/1\n");
}

TEST_CASE("node.key is the 32-byte seed and the loa-trust token fixture is present") {
    const std::filesystem::path root = LOA_GOLDEN_DIR;
    CHECK(slurp(root / "trust/node.key").size() == 32);
    CHECK(!slurp(root / "trust/v1_reshared_token.bin").empty());
}
