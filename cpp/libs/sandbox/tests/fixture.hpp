#pragma once

// Shared fixtures: a temp workspace, the real stub started by the local provider, file helpers.

#include <doctest/doctest.h>

#include <fstream>
#include <sstream>
#include <thread>

#include <unistd.h>

#include "loa/runtime/proc.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/sandbox/sandbox.hpp"

namespace sb = loa::sandbox;
namespace fs = std::filesystem;

inline sb::Machine machine() { return sb::Machine{fs::path(LOA_SANDBOX_STUB_PATH), std::nullopt}; }

inline std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

inline void write_file(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

inline std::string sh(const fs::path& dir, const std::string& script) {
    auto out = loa::runtime::run({.program = "/bin/sh", .args = {"-c", script}, .cwd = dir});
    REQUIRE(out);
    REQUIRE_MESSAGE(out->status.ok(), out->err);
    return out->out;
}

// A git repository with one committed file.
inline void init_repo(const fs::path& dir) {
    write_file(dir / "a.txt", "one\n");
    sh(dir, "git init -q && git -c user.name=t -c user.email=t@t add -A && git -c user.name=t -c user.email=t@t commit -qm init");
}

// The real stub in `root`, through the local provider.
struct Stub {
    loa::runtime::TempDir dir = std::move(*loa::runtime::TempDir::create());
    std::unique_ptr<sb::Sandbox> sandbox;
    std::shared_ptr<sb::Client> client;

    explicit Stub(std::optional<fs::path> root = std::nullopt) {
        const auto* local = sb::find_provider(sb::Kind::local);
        auto started = local->start(machine(), {}, sb::Spec{"test", root.value_or(dir.path()), {{"PATH", "/usr/bin:/bin"}}, {}});
        REQUIRE(started);
        sandbox = std::move(*started);
        auto connected = sb::Client::connect(sandbox->channel);
        REQUIRE(connected);
        client = *connected;
    }
    ~Stub() {
        (void)client->shutdown();
        (void)sandbox->stop();
    }
};
