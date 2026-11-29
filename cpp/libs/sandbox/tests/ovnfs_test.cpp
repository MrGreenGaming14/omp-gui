// The ovnfs checkout backend (Rust `loa_sandbox::isolation::Ovnfs`, feature `ovnfs`), against a
// scripted `ovnfs` on PATH that makes its checkouts with `git clone`. Without the build option
// the backends are the Git ones, whatever is installed.

#include <doctest/doctest.h>

#include <cstdlib>
#include <format>
#include <fstream>
#include <sstream>
#include <string>

#include "loa/runtime/tempfile.hpp"
#include "loa/sandbox/isolation.hpp"

namespace fs = std::filesystem;
namespace sb = loa::sandbox;

namespace {

void write_file(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

#ifdef LOA_SANDBOX_OVNFS
void sh(const fs::path& dir, const std::string& command) {
    const auto line = std::format("cd '{}' && {} >/dev/null 2>&1", dir.string(), command);
    REQUIRE_MESSAGE(std::system(line.c_str()) == 0, command);
}

// A committed Git repository to check out (only the ovnfs-on tests use it).
loa::runtime::TempDir repository() {
    auto dir = loa::runtime::TempDir::create().value();
    sh(dir.path(), "git init -q");
    write_file(dir.path() / "tracked.txt", "original\n");
    sh(dir.path(), "git add . && git -c user.name=Test -c user.email=t@example.org commit -qm baseline");
    return dir;
}
#endif

// Puts a scripted `ovnfs` first on PATH for its lifetime. It logs each call to `calls.log` and
// keeps its checkouts under `store/`; `--no-dir` makes `new` print a directory it never made.
class FakeOvnfs {
  public:
    explicit FakeOvnfs(bool broken = false) : bin_(loa::runtime::TempDir::create().value()) {
        const auto script = bin_.path() / "ovnfs";
        write_file(script, std::format(R"(#!/bin/sh
echo "$*" >> '{0}/calls.log'
case "$1" in
  new) dir='{0}/store/'"$3"
       {1}
       echo "$dir" ;;
  rm) rm -rf '{0}/store/'"$2" ;;
esac
)",
                                       bin_.path().string(),
                                       broken ? ":" : "mkdir -p '" + (bin_.path() / "store").string() + "' && git clone -q --no-hardlinks \"$PWD\" \"$dir\" >/dev/null 2>&1"));
        fs::permissions(script, fs::perms::owner_all);
        if (const char* path = std::getenv("PATH")) saved_ = path;
        ::setenv("PATH", (bin_.path().string() + ":" + saved_).c_str(), 1);
    }
    ~FakeOvnfs() { ::setenv("PATH", saved_.c_str(), 1); }
    FakeOvnfs(const FakeOvnfs&) = delete;
    FakeOvnfs& operator=(const FakeOvnfs&) = delete;

    [[nodiscard]] std::string calls() const { return read_file(bin_.path() / "calls.log"); }
    [[nodiscard]] fs::path store() const { return bin_.path() / "store"; }

  private:
    loa::runtime::TempDir bin_;
    std::string saved_;
};

} // namespace

#ifdef LOA_SANDBOX_OVNFS

TEST_CASE("an installed ovnfs is the only checkout backend") {
    const FakeOvnfs ovnfs;
    CHECK(sb::backend_name() == "ovnfs");
}

TEST_CASE("ovnfs checkouts isolate changes and are removed with the checkout") {
    auto repo = repository();
    const FakeOvnfs ovnfs;
    fs::path root;
    {
        auto checkout = sb::IsolatedCheckout::create(repo.path());
        REQUIRE_MESSAGE(checkout, (checkout ? "" : checkout.error().message()));
        root = checkout->path();
        CHECK(root.parent_path() == ovnfs.store());
        write_file(root / "tracked.txt", "changed\n");
        CHECK(read_file(repo.path() / "tracked.txt") == "original\n");
        auto patch = checkout->patch();
        REQUIRE(patch);
        const auto files = sb::patch_files(*patch);
        REQUIRE(files.size() == 1);
        CHECK(files[0] == sb::PatchFile{"tracked.txt", 1, 1, false});
    }
    CHECK_FALSE(fs::exists(root));
    const auto calls = ovnfs.calls();
    CHECK(calls.starts_with("new --name loa-sandbox-"));
    CHECK(calls.find("\nrm loa-sandbox-") != std::string::npos);
}

TEST_CASE("an ovnfs failure does not fall back to Git") {
    auto repo = repository();
    const FakeOvnfs ovnfs(/*broken=*/true);
    auto checkout = sb::IsolatedCheckout::create(repo.path());
    REQUIRE_FALSE(checkout);
    CHECK(checkout.error().message().find("ovnfs returned no checkout directory") != std::string::npos);
    // The checkout it named is removed again.
    CHECK(ovnfs.calls().find("\nrm loa-sandbox-") != std::string::npos);
}

#else

TEST_CASE("without the ovnfs option an installed ovnfs is ignored") {
    const FakeOvnfs ovnfs;
    CHECK(sb::backend_name() == "git worktree");
}

#endif
