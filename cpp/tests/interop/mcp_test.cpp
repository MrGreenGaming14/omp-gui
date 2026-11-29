// MCP between the C++ and the Rust app (rmcp 3.11): each client against the other's server on stdio
// and streamable HTTP, and both against a server that only speaks 2025-06-18. What crosses the wire
// must equal what the Rust pair exchanged (`cpp/tests/golden/mcp/handshake/*`) byte for byte.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>

#include "loa/mcp/manager.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/tempfile.hpp"
#include "mcp_echo.hpp"
#include "rust_process.hpp"

using namespace loa::mcp;
namespace fs = std::filesystem;
namespace json = loa::runtime::json;
using namespace std::chrono_literals;

namespace {

constexpr auto LIMIT = 20s;

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in, path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

std::string golden(std::string_view name) { return read_file(fs::path(LOA_GOLDEN_DIR) / "mcp" / "handshake" / name); }

loa::runtime::TempDir temp_dir() {
    auto dir = loa::runtime::TempDir::create();
    REQUIRE(dir);
    return std::move(*dir);
}

ServerSpec stdio_spec(std::string command, std::vector<std::string> args) {
    auto spec = ServerSpec::make("golden", StdioSpec{std::move(command), std::move(args), {}, std::nullopt});
    REQUIRE(spec);
    return *spec;
}

ServerSpec http_spec(const std::string& url) {
    auto http = HttpSpec::make(url);
    REQUIRE(http);
    auto spec = ServerSpec::make("golden", *http);
    REQUIRE(spec);
    return *spec;
}

// The C++ app's client: start, list, call `echo` with "hi", shut down (what `mcp-client` does in Rust).
void cpp_client(ServerSpec spec) {
    auto manager = Manager::make(Options{Backoff{10ms, 200ms}, LIMIT});
    REQUIRE(manager);
    REQUIRE(manager->add(std::move(spec)));
    REQUIRE(manager->start("golden"));
    auto watch = manager->watch("golden");
    REQUIRE(watch);
    auto status = watch->wait_for([](const Status& s) { return s != Status::starting() && s != Status::stopped(); }, LIMIT);
    REQUIRE(status);
    REQUIRE_MESSAGE(*status == Status::running(), "server didn't run");
    auto tools = manager->tools("golden", AllowAll());
    REQUIRE(tools);
    REQUIRE(tools->size() == 1);
    CHECK(tools->front().name == "echo");
    auto result = manager->call_tool("golden", "echo", model::JsonObject{{"text", "hi"}}, AllowAll());
    REQUIRE_MESSAGE(result, result.error().to_string());
    REQUIRE(result->text());
    CHECK(*result->text() == "hi");
    manager->shutdown();
}

// The Rust app's client against `spec` (`loa-interop mcp-client`).
void rust_client(const json::Value& spec) {
    const auto out = interop::run_json({"mcp-client", json::dump(spec)});
    CHECK(json::dump(out) == R"({"tools":["echo"],"call":{"content":[{"type":"text","text":"hi"}],"isError":false}})");
}

json::Value stdio_json(const std::string& command, std::vector<std::string> args) {
    json::Array list;
    for (auto& a : args) list.emplace_back(std::move(a));
    return json::Object{{"name", "golden"}, {"type", "stdio"}, {"command", command}, {"args", std::move(list)}};
}

} // namespace

TEST_CASE("mcp: the C++ client and the Rust server on stdio say what the Rust pair says") {
    auto dir = temp_dir();
    cpp_client(stdio_spec(interop::rust_binary(), {"mcp-serve-stdio", dir.path().string()}));
    CHECK(read_file(dir.path() / "client.jsonl") == golden("stdio.client.jsonl"));
    CHECK(read_file(dir.path() / "server.jsonl") == golden("stdio.server.jsonl"));
}

TEST_CASE("mcp: the Rust client and the C++ server on stdio say what the Rust pair says") {
    auto dir = temp_dir();
    rust_client(stdio_json(LOA_INTEROP_MCP_SERVER, {"stdio", dir.path().string()}));
    CHECK(read_file(dir.path() / "client.jsonl") == golden("stdio.client.jsonl"));
    CHECK(read_file(dir.path() / "server.jsonl") == golden("stdio.server.jsonl"));
}

TEST_CASE("mcp: the C++ client and the Rust server over streamable HTTP exchange what the Rust pair does") {
    auto dir = temp_dir();
    const auto log = dir.path() / "http.jsonl";
    interop::Process server({"mcp-serve-http", log.string()});
    const auto url = server.read_line();
    cpp_client(http_spec(url));
    CHECK(server.finish() == 0);
    CHECK(read_file(log) == golden("http.jsonl"));
}

TEST_CASE("mcp: the Rust client and the C++ server over streamable HTTP") {
    loa::runtime::Executor exec(2);
    auto served = interop::mcp_echo_server().serve_http(exec, "127.0.0.1", 0);
    REQUIRE(served);
    rust_client(json::Object{{"name", "golden"}, {"type", "http"}, {"url", served->url()}});
}

TEST_CASE("mcp: both clients fall back to a server that only speaks 2025-06-18") {
    auto dir = temp_dir();
    const auto cpp_log = dir.path() / "cpp.jsonl";
    cpp_client(stdio_spec(interop::rust_binary(), {"mcp-log-server", cpp_log.string(), "2025-06-18"}));
    CHECK(read_file(cpp_log) == golden("client-2025-06-18.jsonl"));
    const auto rust_log = dir.path() / "rust.jsonl";
    rust_client(stdio_json(interop::rust_binary(), {"mcp-log-server", rust_log.string(), "2025-06-18"}));
    CHECK(read_file(rust_log) == golden("client-2025-06-18.jsonl"));
}
