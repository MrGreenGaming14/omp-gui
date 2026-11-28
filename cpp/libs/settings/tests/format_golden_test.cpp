// Byte-exact checks against Rust goldens: the omp RPC frames of `models/rpc.rs` (`settings/rpc/*.jsonl`) and the
// `updates.rs` serde forms (`settings/updates/*.jsonl`), written by `cpp/tests/format_golden_gen`. Each line is one
// `serde_json::to_string` value; it must decode and re-encode to the same bytes.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "loa/runtime/json.hpp"
#include "loa/settings/models/rpc.hpp"
#include "loa/settings/updates.hpp"

namespace fs = std::filesystem;
namespace json = loa::runtime::json;
namespace rpc = loa::settings::models::rpc;
namespace up = loa::settings;

namespace {

std::vector<std::string> lines(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    REQUIRE(text.ends_with('\n'));
    std::vector<std::string> out;
    for (std::size_t at = 0; at < text.size();) {
        const auto end = text.find('\n', at);
        out.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

// Decodes every line of `file` with `decode` and re-encodes it with `to_json`; returns the decoded values.
template <class Decode>
auto round_trip(const char* dir, const char* file, Decode decode) {
    const auto path = fs::path(LOA_GOLDEN_DIR) / "settings" / dir / file;
    using T = typename decltype(decode(std::declval<const json::Value&>()))::value_type;
    std::vector<T> values;
    for (const auto& line : lines(path)) {
        INFO(file << ": " << line);
        auto parsed = json::parse(line);
        REQUIRE(parsed.has_value());
        auto value = decode(*parsed);
        REQUIRE(value.has_value());
        CHECK(json::dump(to_json(*value)) == line);
        values.push_back(std::move(*value));
    }
    REQUIRE_FALSE(values.empty());
    return values;
}

template <class T>
auto updates(const char* file) {
    return round_trip("updates", file, [](const json::Value& v) { return up::from_json<T>(v); });
}

} // namespace

TEST_CASE("format: omp RPC frames re-encode byte for byte") {
    using rpc::to_json;
    round_trip("rpc", "login_provider.jsonl", rpc::login_provider_from_json);
    round_trip("rpc", "model_cost.jsonl", rpc::model_cost_from_json);
    round_trip("rpc", "thinking_config.jsonl", rpc::thinking_config_from_json);
    const auto models = round_trip("rpc", "model_info.jsonl", rpc::model_info_from_json);
    CHECK(models[0].selector() == "gw/m1");
    CHECK(models[0].context_window == std::optional<std::uint64_t>{200000});
    CHECK_FALSE(models[1].thinking.has_value());
    const auto requests = round_trip("rpc", "login_ui_request.jsonl", rpc::login_ui_request_from_json);
    REQUIRE(requests.size() == 7);
    CHECK(std::holds_alternative<rpc::OpenUrl>(requests[0]));
    CHECK(std::holds_alternative<rpc::Notify>(requests[2]));
    CHECK(std::holds_alternative<rpc::Input>(requests[4]));
    CHECK(std::holds_alternative<rpc::Cancel>(requests[6]));
    round_trip("rpc", "ui_response.jsonl", rpc::ui_response_from_json);
    round_trip("rpc", "logout_account.jsonl", rpc::logout_account_from_json);
}

TEST_CASE("format: updates JSON forms re-encode byte for byte") {
    using up::to_json;
    updates<up::ProductKind>("product_kind.jsonl");
    updates<up::Checksum>("checksum.jsonl");
    CHECK(updates<up::ArchiveFormat>("archive_format.jsonl").size() == 4);
    updates<up::Artifact>("artifact.jsonl");
    updates<up::Release>("release.jsonl");
    updates<up::RateLimit>("rate_limit.jsonl");
    CHECK(updates<up::GateCheck>("gate_check.jsonl").size() == 6);
    updates<up::Verdict>("verdict.jsonl");
    updates<up::CheckResult>("check_result.jsonl");
    const auto reports = updates<up::GateReport>("gate_report.jsonl");
    CHECK_FALSE(reports[0].is_clean());
    updates<up::HeldUpdate>("held_update.jsonl");
    updates<up::Active>("active.jsonl");
    updates<up::PeerInfo>("peer_info.jsonl");
    CHECK(updates<up::Standing>("standing.jsonl").size() == 4);
    updates<up::ProtocolStatus>("protocol_status.jsonl");
    updates<up::PeerStanding>("peer_standing.jsonl");
}
