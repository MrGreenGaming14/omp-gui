// Recorded native streams replayed through each harness's mapper, compared with their goldens
// (`LOA_BLESS=1` rewrites them).
#include <doctest/doctest.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <sstream>

#include "../src/acp/mapper.hpp"
#include "../src/claude/mapper.hpp"
#include "../src/codex/mapper.hpp"
#include "../src/omp/mapper.hpp"
#include "../src/omp2/mapper.hpp"
#include "../src/opencode/mapper.hpp"
#include "loa/core/xml.hpp"
#include "loa/harness/harness.hpp"

using namespace loa;
using namespace loa::core;
namespace fs = std::filesystem;
namespace json = runtime::json;
using Json = json::Value;

namespace {

const fs::path FIXTURES = LOA_HARNESS_FIXTURES;

// Non-blank, non-comment lines.
std::vector<std::string> lines(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), path.string());
    std::vector<std::string> out;
    for (std::string line; std::getline(in, line);) {
        const auto start = line.find_first_not_of(" \t\r\n");
        if (start != std::string::npos && line[start] != '#') out.push_back(line);
    }
    return out;
}

std::string field(const Json& v, std::string_view key, std::string_view fallback = "") {
    const Json* f = v.find(key);
    return f && f->as_string() ? *f->as_string() : std::string(fallback);
}

// A fixture's `{"$":"answer","request","values","reason"?,"by"?}` for the waiting decision with that request id.
std::pair<NodeId, contracts::Answer> fixture_answer(const Dom& dom, const Json& line) {
    const Json* request = line.find("request");
    const std::string key = request ? loa::harness::kit::id_key(*request) : "";
    std::optional<NodeId> decision;
    for (const auto& node : dom.iter())
        if (node.kind == ElementKind::Decision && node.str_attr(attr::STATUS) == "waiting" && node.str_attr(attr::REQUEST_ID) == key)
            decision = node.id;
    REQUIRE_MESSAGE(decision, "no waiting decision for request " << key);
    std::vector<std::string> values;
    if (const Json* list = line.find("values"); list && list->as_array())
        for (const auto& v : *list->as_array())
            if (v.as_string()) values.push_back(*v.as_string());
    std::optional<std::string> reason;
    if (const Json* r = line.find("reason"); r && r->as_string()) reason = *r->as_string();
    return {*decision, contracts::Answer{*decision, std::move(values), std::move(reason), field(line, "by", "owner")}};
}

std::string canonical(Json v) {
    loa::harness::kit::jx::sort_json(v);
    return json::dump(v);
}

// The DOM's XML without the seq comment; `mask` also blanks the timestamps.
std::string render(const Dom& dom, bool mask) {
    std::istringstream xml(xml::to_string(dom));
    std::string out;
    std::size_t n = 0;
    for (std::string line; std::getline(xml, line); ++n) {
        if (line.starts_with("<!--") || (mask && (n == 0 && line.starts_with("<?xml")))) continue;
        if (mask)
            for (std::string_view name : {" started.int=\"", " ended.int=\"", " created.int=\""})
                for (auto at = line.find(name); at != std::string::npos; at = line.find(name, at + 1)) {
                    const auto from = at + name.size(), to = line.find('"', from);
                    line.replace(from, to - from, "T");
                }
        out += line + "\n";
    }
    return out;
}

void golden(const fs::path& path, const std::string& actual) {
    if (std::getenv("LOA_BLESS")) std::ofstream(path, std::ios::binary) << actual;
    std::ifstream in(path, std::ios::binary);
    const std::string expected(std::istreambuf_iterator<char>{in}, {});
    CHECK_MESSAGE(expected == actual, path.string() << " differs (LOA_BLESS=1 rewrites it)\n" << actual);
}

NodeId root(PatchSink& sink, std::string_view harness, bool schema = true) {
    Attrs attrs{{"id", Value("s")}, {"harness", Value(harness)}, {"node", Value("owner")}, {"created", Value(std::int64_t{1})}};
    if (schema) attrs.insert_or_assign("schema", Value(std::int64_t{1}));
    return sink.commit_at(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, std::move(attrs)), 0).value().node;
}

std::pair<std::string_view, std::string_view> split(std::string_view s, std::string_view sep) {
    const auto at = s.find(sep);
    return at == s.npos ? std::pair{s, std::string_view{}} : std::pair{s.substr(0, at), s.substr(at + sep.size())};
}

// `! answer <nth> <v1,v2|{json}>[ | reason]`: the nth decision and the answer.
std::pair<NodeId, contracts::Answer> answer_of(const Dom& dom, std::string_view rest, std::string by) {
    const auto [nth, tail] = split(rest, " ");
    auto [values, reason] = split(tail, " | ");
    std::vector<NodeId> decisions;
    for (const Node& node : dom.iter())
        if (node.kind == ElementKind::Decision) decisions.push_back(node.id);
    const auto index = std::stoul(std::string(nth));
    REQUIRE(index < decisions.size());
    contracts::Answer answer;
    answer.by = std::move(by);
    if (!reason.empty()) answer.reason = std::string(reason);
    if (values.starts_with('{')) answer.values.emplace_back(values);
    else
        for (;;) {
            auto [value, more] = split(values, ",");
            answer.values.emplace_back(value);
            if (more.empty()) break;
            values = more;
        }
    return {decisions[index], std::move(answer)};
}

std::string state_name(contracts::SessionState s) {
    constexpr std::string_view names[] = {"Idle", "Running", "Waiting", "Closed"};
    return std::string(names[static_cast<int>(s)]);
}

std::vector<fs::path> streams(std::string_view harness) {
    std::vector<fs::path> out;
    for (const auto& e : fs::directory_iterator(FIXTURES / harness))
        if (e.path().extension() == ".jsonl") out.push_back(e.path());
    std::ranges::sort(out);
    return out;
}

// ---- one replay per harness: the fixture's stream in, the golden's text out ----

std::string replay_omp(const fs::path& fixture) {
    namespace m = loa::harness::omp;
    MemorySink sink;
    m::Mapper mapper(root(sink, "omp"));
    std::string replies;
    for (const auto& line : lines(fixture)) {
        Json raw = json::parse(line).value();
        const std::string tag = field(raw, "$");
        loa::Result<std::vector<m::Reply>> out;
        if (tag == "answer") {
            auto [decision, answer] = fixture_answer(sink.dom(), raw);
            auto reply = mapper.answer(decision, answer, DomWriter(sink).at(0));
            out = reply.transform([](auto&& r) { return r ? std::vector<m::Reply>{std::move(*r)} : std::vector<m::Reply>{}; });
        } else if (tag == "send") {
            out = mapper.apply(m::Sent{field(raw, "id"), contracts::Prompt{field(raw, "text"), {}, "owner"}}, DomWriter(sink).at(0));
        } else {
            out = mapper.apply(m::InputFrame{std::move(raw)}, DomWriter(sink).at(0));
        }
        REQUIRE_MESSAGE(out, line);
        for (const auto& r : *out) {
            replies += "ui " + canonical(r.response) + "\n";
            if (r.steer) replies += "steer " + json::dump(Json(*r.steer)) + "\n";
        }
    }
    return render(sink.dom(), false) + "\n--- replies\n" + replies;
}

std::string replay_acp(const fs::path& fixture) {
    namespace m = loa::harness::acp;
    MemorySink sink;
    m::AcpMapper mapper(root(sink, "acp"), std::string("fake-model"));
    mapper.adopt_native("s-1");
    std::string replies;
    for (const auto& line : lines(fixture)) {
        const Json raw = json::parse(line).value();
        const std::string kind = field(raw, "$");
        const Json* error = raw.find("error");
        const DomWriter w = DomWriter(sink).at(0);
        loa::Result<std::vector<m::Reply>> out;
        if (kind == "answer") {
            auto [decision, answer] = fixture_answer(sink.dom(), raw);
            out = mapper.answer(decision, answer, w).transform([](auto&& r) {
                return r ? std::vector<m::Reply>{std::move(*r)} : std::vector<m::Reply>{};
            });
        } else {
            m::Input in = kind == "send"      ? m::Input(m::input::Prompt{"1", contracts::Prompt{field(raw, "text"), {}, "owner"}})
                          : kind == "result"  ? m::Input(m::input::Response{"1", error && error->as_string()
                                                                                    ? std::expected<Json, std::string>(std::unexpected(*error->as_string()))
                                                                                    : std::expected<Json, std::string>(raw.find("result") ? *raw.find("result") : Json())})
                          : kind == "interrupt" ? m::Input(m::input::Interrupt{})
                          : kind == "closed"    ? m::Input(m::input::Closed{false})
                          : kind == "load"      ? m::Input(m::input::Load{"99"})
                          : kind == "loaded"    ? m::Input(m::input::Response{"99", Json()})
                          : field(raw, "method") == "session/update"
                              ? m::Input(m::input::Update{raw.find("params") ? *raw.find("params") : Json()})
                              : m::Input(m::input::Permission{raw.find("id") ? *raw.find("id") : Json(),
                                                              raw.find("params") ? *raw.find("params") : Json()});
            out = mapper.apply(std::move(in), w);
        }
        REQUIRE_MESSAGE(out, line);
        for (const auto& r : *out) {
            if (const auto* respond = std::get_if<m::reply::Respond>(&r))
                replies += json::dump(Json(json::Object{{"id", respond->id}, {"result", respond->result}})) + "\n";
            else if (const auto* reject = std::get_if<m::reply::Reject>(&r))
                replies += json::dump(Json(json::Object{{"id", reject->id}, {"error", reject->message}})) + "\n";
            else replies += "notify session/cancel\n";
        }
    }
    return render(sink.dom(), false) + "\n--- replies\n" + replies;
}

std::string replay_opencode(const fs::path& fixture) {
    namespace m = loa::harness::opencode;
    MemorySink sink;
    m::RootInfo info;
    info.session_id = "s";
    info.node = "owner";
    info.native = Json(json::Object{{"id", "ses_1"}, {"time", json::Object{{"created", 1}}}});
    auto mapper = m::Mapper::start(DomWriter(sink).at(0), std::move(info));
    REQUIRE(mapper);
    for (const auto& line : lines(fixture)) {
        auto out = mapper->apply_event(DomWriter(sink).at(0), json::parse(line).value());
        REQUIRE_MESSAGE(out, line);
    }
    return render(sink.dom(), false);
}

std::string replay_omp2(const fs::path& fixture) {
    namespace m = loa::harness::omp2;
    MemorySink sink;
    m::Omp2Mapper mapper(root(sink, "omp2", false));
    const DomWriter w = DomWriter(sink).at(0);
    std::string replies;
    for (const auto& line : lines(fixture)) {
        const Json frame = json::parse(line).value();
        const auto* control = frame.find("$");
        const std::string verb = control && control->as_string() ? std::string(*control->as_string()) : "";
        if (verb == "send") {
            REQUIRE(mapper.begin(w, contracts::Prompt{std::string(*frame.find("text")->as_string()), {}, "owner"}));
        } else if (verb == "answer") {
            std::vector<std::string> values;
            for (const auto& v : *frame.find("values")->as_array()) values.emplace_back(*v.as_string());
            NodeId decision;
            const Dom dom = sink.dom();
            for (const auto& node : dom.iter())
                if (node.kind == ElementKind::Decision && node.str_attr(attr::STATUS) == "waiting" && node.id.value > decision.value)
                    decision = node.id;
            auto reply = mapper.answer(decision, contracts::Answer{decision, std::move(values), std::nullopt, "owner"}, w);
            REQUIRE_MESSAGE(reply.has_value(), line << (reply ? std::string() : reply.error().msg));
            if (*reply) replies += json::dump(**reply) + "\n";
        } else {
            REQUIRE_MESSAGE(mapper.apply(frame, w), line);
        }
    }
    return render(sink.dom(), true) + "\n--- replies\n" + replies;
}

std::string replay_claude(const fs::path& fixture) {
    namespace m = loa::harness::claude;
    contracts::SessionConfig config;
    config.session_id = "app-session";
    config.node = "node-key";
    config.cwd = "/work/demo";
    config.model = "claude-sonnet-x";
    auto sink = std::make_unique<MemorySink>();
    auto mapper = m::Mapper::create(sink.get(), config);
    REQUIRE(mapper);
    std::string log;
    int prompts = 0;
    for (const auto& line : lines(fixture)) {
        Result<> outcome;
        if (!line.starts_with("! ")) {
            auto out = mapper->handle(json::parse(line).value());
            if (!out) log += "! error " + out.error().msg + "\n";
            else if (*out) {
                if (const auto* write = std::get_if<m::Write>(&**out)) log += "> " + canonical(write->value) + "\n";
                else {
                    const auto& mcp = std::get<m::Mcp>(**out);
                    log += "> mcp " + mcp.request_id + " " + mcp.server + " " + canonical(mcp.message) + "\n";
                }
            }
            continue;
        }
        const auto [verb, rest] = split(std::string_view(line).substr(2), " ");
        if (verb == "prompt") {
            ++prompts;
            if (auto t = mapper->open_turn(rest, "alice", "p" + std::to_string(prompts)); !t) outcome = std::unexpected(t.error());
        } else if (verb == "answer") {
            auto [decision, answer] = answer_of(sink->dom(), rest, "alice");
            auto reply = mapper->answer(decision, answer);
            if (!reply) outcome = std::unexpected(reply.error());
            else if (*reply) log += "> " + canonical(**reply) + "\n";
        } else if (verb == "interrupt") {
            outcome = mapper->interrupt();
        } else if (verb == "attach") {
            auto dom = sink->dom();
            sink = std::make_unique<MemorySink>(dom);
            auto attached = m::Mapper::attach(sink.get(), dom);
            if (attached) mapper = std::move(attached);
            else outcome = std::unexpected(attached.error());
        } else if (verb == "state") {
            log += "= " + state_name(mapper->state()) + "\n";
        } else if (verb == "dom") {
            log += render(sink->dom(), true);
        } else {
            FAIL("unknown directive " << verb);
        }
        if (!outcome) log += "! error " + outcome.error().msg + "\n";
    }
    return log + render(sink->dom(), true);
}

std::string replay_codex(const fs::path& fixture) {
    namespace m = loa::harness::codex;
    contracts::SessionConfig config;
    config.session_id = "session-invented";
    config.node = "local-node";
    config.cwd = "/work/invented";
    config.model = "gpt-invented";
    auto sink = std::make_unique<MemorySink>();
    auto mapper = m::Mapper::start(config, "thread-one", "gpt-invented", DomWriter(*sink));
    REQUIRE(mapper);
    std::string log;
    for (const auto& line : lines(fixture)) {
        const DomWriter w(*sink);
        Result<std::optional<m::Reply>> outcome = std::optional<m::Reply>{};
        if (line.starts_with("! ")) {
            auto [verb, rest] = split(std::string_view(line).substr(2), " ");
            Result<> action;
            if (verb == "prompt") action = mapper->begin_turn({std::string(rest), {}, "person"}, w);
            else if (verb == "accepted") action = mapper->turn_accepted(rest, w);
            else if (verb == "rejected") action = mapper->turn_rejected(rest, w);
            else if (verb == "model") action = mapper->set_model(rest, w);
            else if (verb == "effort") action = mapper->set_effort(rest, w);
            else if (verb == "mode") action = mapper->set_mode(rest == "plan" ? SessionMode::Plan : SessionMode::Normal, w);
            else if (verb == "exited") action = mapper->process_exited(rest, w);
            else if (verb == "attach") {
                auto dom = sink->dom();
                sink = std::make_unique<MemorySink>(dom);
                auto attached = m::Mapper::attach(dom, DomWriter(*sink));
                if (attached) mapper = std::move(attached);
                else action = std::unexpected(attached.error());
            } else if (verb == "state") log += "= " + state_name(mapper->state()) + "\n";
            else if (verb == "answer") {
                auto [decision, answer] = answer_of(sink->dom(), rest, "person");
                outcome = mapper->answer(decision, answer, w);
            } else FAIL("unknown directive " << verb);
            if (!action) outcome = std::unexpected(action.error());
        } else {
            const Json message = json::parse(line).value();
            const Json* id = message.find("id");
            const Json* params = message.find("params");
            outcome = mapper->handle(id ? std::optional(*id) : std::nullopt, *message.find("method")->as_string(), params ? *params : Json{}, w);
        }
        if (!outcome) log += "! error " + outcome.error().msg + "\n";
        else if (const auto& r = *outcome) {
            log += "> " + json::dump(r->id);
            switch (r->kind) {
            case m::Reply::Kind::Result: log += " " + canonical(r->result); break;
            case m::Reply::Kind::Error: log += " error " + std::to_string(r->code) + " " + r->message; break;
            case m::Reply::Kind::HostTool: log += " host " + r->tool + " " + r->arguments; break;
            }
            log += '\n';
        }
    }
    return log + render(sink->dom(), true);
}

// A native session file imported through the harness's `NativeOps`.
std::string import_native(std::string_view harness, const fs::path& file) {
    const auto* row = loa::harness::find(harness);
    REQUIRE(row);
    MemorySink sink;
    auto imported = row->native->import(file, sink);
    REQUIRE_MESSAGE(imported.has_value(), (imported ? std::string() : imported.error().msg));
    return render(sink.dom(), true);
}

} // namespace

TEST_CASE("recorded streams replay to their goldens") {
    struct Row {
        std::string_view harness;
        std::string (*replay)(const fs::path&);
    };
    for (const Row& row : {Row{"omp", replay_omp}, Row{"acp", replay_acp}, Row{"opencode", replay_opencode}, Row{"omp2", replay_omp2},
                           Row{"claude", replay_claude}, Row{"codex", replay_codex}}) {
        const auto files = streams(row.harness);
        REQUIRE_FALSE(files.empty());
        for (const auto& fixture : files) {
            if (fixture.filename() == "rollout-basic.jsonl") continue; // a native file, below
            CAPTURE(fixture.string());
            golden(fs::path(fixture).replace_extension(".golden"), row.replay(fixture));
        }
    }
}

TEST_CASE("native sessions import to their goldens") {
    struct Row {
        std::string_view harness;
        fs::path file, golden;
    };
    for (const Row& row : {Row{"codex", FIXTURES / "codex/rollout-basic.jsonl", FIXTURES / "codex/rollout-basic.golden"},
                           Row{"claude-code", FIXTURES / "claude/native/11111111-2222-4333-8444-555555555555.jsonl",
                               FIXTURES / "claude/native.golden"}}) {
        CAPTURE(row.file.string());
        golden(row.golden, import_native(row.harness, row.file));
    }
}
