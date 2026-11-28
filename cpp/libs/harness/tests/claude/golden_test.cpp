// Port of `crates/loa-harness/tests/claude.rs`: stream transcripts replayed through the
// mapper against the Rust goldens, and malformed optional fields.
// Lines starting `!` drive the session: `prompt <text>`, `answer <nth decision>
// <values,…> [| reason]`, `interrupt`, `attach`, `state`, `dom`.

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

#include "loa/harness/claude/mapper.hpp"
#include "loa/harness/testing/testing.hpp"

using namespace loa::core;
using namespace loa::harness::claude;
using loa::contracts::Answer;
using loa::contracts::SessionConfig;
using loa::contracts::SessionState;
namespace json = loa::runtime::json;

namespace {

std::string state_name(SessionState state) {
    switch (state) {
    case SessionState::Idle: return "Idle";
    case SessionState::Running: return "Running";
    case SessionState::Waiting: return "Waiting";
    case SessionState::Closed: return "Closed";
    }
    return {};
}

// serde_json's `Value` display: object keys sorted.
void sort_json(Json& value) {
    if (auto* object = value.as_object()) {
        for (auto& [key, child] : *object) sort_json(child);
        std::sort(object->begin(), object->end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    } else if (auto* list = value.as_array()) {
        for (auto& child : *list) sort_json(child);
    }
}
std::string canonical(Json value) {
    sort_json(value);
    return json::dump(value);
}

std::pair<std::string_view, std::string_view> split_once(std::string_view s, std::string_view sep) {
    const auto at = s.find(sep);
    return at == s.npos ? std::pair{s, std::string_view{}} : std::pair{s.substr(0, at), s.substr(at + sep.size())};
}

void replay(const std::string& name) {
    const auto dir = std::filesystem::path(LOA_HARNESS_FIXTURES) / "claude";
    std::ifstream in(dir / (name + ".jsonl"));
    REQUIRE_MESSAGE(in.good(), name);
    SessionConfig config;
    config.session_id = "app-session";
    config.node = "node-key";
    config.cwd = "/work/demo";
    config.model = "claude-sonnet-x";
    auto sink = std::make_shared<MemorySink>();
    auto created = Mapper::create(sink, config);
    REQUIRE(created);
    std::optional<Mapper> mapper(std::move(*created));
    std::string log;
    int prompts = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line.starts_with('#')) continue;
        if (!line.starts_with("! ")) {
            auto parsed = json::parse(line);
            REQUIRE_MESSAGE(parsed, line);
            auto out = mapper->handle(std::move(*parsed));
            if (!out) {
                log += "! error " + out.error().message() + "\n";
            } else if (*out) {
                if (const auto* write = std::get_if<Write>(&**out)) log += "> " + canonical(write->value) + "\n";
                else {
                    const auto& mcp = std::get<Mcp>(**out);
                    log += "> mcp " + mcp.request_id + " " + mcp.server + " " + canonical(mcp.message) + "\n";
                }
            }
            continue;
        }
        const auto [verb, rest] = split_once(std::string_view(line).substr(2), " ");
        loa::contracts::Result<> outcome;
        if (verb == "prompt") {
            ++prompts;
            auto turn = mapper->open_turn(rest, "alice", "p" + std::to_string(prompts));
            if (!turn) outcome = std::unexpected(turn.error());
        } else if (verb == "answer") {
            const auto [nth, tail] = split_once(rest, " ");
            const auto sep = tail.find(" | ");
            const auto values = sep == tail.npos ? tail : tail.substr(0, sep);
            Answer answer;
            answer.by = "alice";
            if (sep != tail.npos) answer.reason = std::string(tail.substr(sep + 3));
            for (auto v = values;;) {
                const auto [value, more] = split_once(v, ",");
                answer.values.emplace_back(value);
                if (v.find(',') == v.npos) break;
                v = more;
            }
            const auto index = std::stoul(std::string(nth));
            const auto decision = sink->with_dom([&](const Dom& d) {
                std::size_t i = 0;
                for (const Node& node : d.iter())
                    if (node.kind == ElementKind::Decision && i++ == index) return node.id;
                FAIL("no decision " << index);
                return NodeId{};
            });
            auto reply = mapper->answer(decision, answer);
            if (!reply) outcome = std::unexpected(reply.error());
            else if (*reply) log += "> " + canonical(**reply) + "\n";
        } else if (verb == "interrupt") {
            outcome = mapper->interrupt();
        } else if (verb == "attach") {
            auto dom = sink->dom();
            sink = std::make_shared<MemorySink>(dom);
            auto attached = Mapper::attach(sink, dom);
            if (attached) mapper.emplace(std::move(*attached));
            else outcome = std::unexpected(attached.error());
        } else if (verb == "state") {
            log += "= " + state_name(mapper->state()) + "\n";
        } else if (verb == "dom") {
            log += loa::harness::testing::render(sink->dom());
        } else {
            FAIL("unknown directive " << verb);
        }
        if (!outcome) log += "! error " + outcome.error().message() + "\n";
    }
    log += loa::harness::testing::render(sink->dom());
    const auto golden = loa::harness::testing::golden(dir / (name + ".golden"), log);
    CHECK_MESSAGE(golden.has_value(), name << ": " << (golden ? std::string() : golden.error()));
}

} // namespace

TEST_CASE("claude: transcripts replay to their goldens") {
    for (const char* name : {"streamed", "complete", "decisions", "interrupt", "jobs", "attach"}) {
        CAPTURE(name);
        replay(name);
    }
}

TEST_CASE("claude: malformed optional fields do not discard known events") {
    auto sink = std::make_shared<MemorySink>();
    auto created = Mapper::create(sink, SessionConfig{});
    REQUIRE(created);
    auto& mapper = *created;
    REQUIRE(mapper.open_turn("hello", "alice", "p1"));
    REQUIRE(mapper.handle(json::parse(R"({"type":"assistant","uuid":42,"message":{"content":[{"type":"text","text":"hello"}]}})").value()));
    REQUIRE(mapper.handle(json::parse(R"({"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{},"description":12}})").value()));
    CHECK(mapper.state() == SessionState::Waiting);
    REQUIRE(mapper.handle(json::parse(R"({"type":"result","subtype":"success","usage":{"input_tokens":"bad"}})").value()));
    CHECK(mapper.state() == SessionState::Idle);
    const auto dom = sink->dom();
    bool message = false, cancelled = false;
    for (const Node& n : dom.iter()) {
        message |= n.kind == ElementKind::Message && n.text == "hello";
        cancelled |= n.kind == ElementKind::Decision && n.str_attr(attr::STATUS) == std::optional<std::string_view>("cancelled");
    }
    CHECK(message);
    CHECK(cancelled);
}
