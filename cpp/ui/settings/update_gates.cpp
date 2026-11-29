// First: `loa/p2p/node.hpp` declares a member named `emit`, which the Qt headers define away.
#include "loa/p2p/node.hpp"

#include "settings/update_gates.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include "loa/runtime/fs.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/proc.hpp"

namespace loa::ui {

namespace {

#include "update_gates_goldens.inc"

namespace json = runtime::json;
namespace up = updater;
using Json = json::Value;
using Path = std::filesystem::path;
using ms = std::chrono::milliseconds;

struct Golden {
    std::string_view name, jsonl;
};
constexpr std::array<Golden, 2> GOLDENS{{{"basic", GOLDEN_BASIC}, {"branched", GOLDEN_BRANCHED}}};

// Keep probes from loading project context, skills, rules, language servers or extensions.
constexpr std::array<std::string_view, 6> QUIET{"--no-context-files", "--no-rules", "--no-skills",
                                                "--no-title",         "--no-lsp",   "--no-extensions"};

std::string_view trim(std::string_view s) {
    constexpr std::string_view ws = " \t\r\n\v\f";
    const auto b = s.find_first_not_of(ws);
    if (b == std::string_view::npos) return {};
    return s.substr(b, s.find_last_not_of(ws) - b + 1);
}

// Split on `\n`, a trailing `\r` dropped, no empty last line.
std::vector<std::string_view> lines(std::string_view text) {
    std::vector<std::string_view> out;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        auto line = text.substr(0, nl);
        if (line.ends_with('\r')) line.remove_suffix(1);
        out.push_back(line);
        if (nl == std::string_view::npos) break;
        text.remove_prefix(nl + 1);
    }
    return out;
}

const std::string* str_field(const Json& v, std::string_view key) {
    const auto* f = v.find(key);
    return f ? f->as_string() : nullptr;
}

std::string first_line(std::string_view text) {
    for (auto line : lines(text))
        if (auto t = trim(line); !t.empty()) return std::string(t);
    return {};
}

Result<runtime::TempDir> workdir() {
    auto dir = runtime::TempDir::create();
    if (!dir) return fail(Errc::io, "creating a probe directory: " + dir.error().to_string());
    return std::move(*dir);
}

// One `omp --mode rpc` process speaking protocol v1 (no negotiation, no chunks). Every wait ends
// at the deadline set at spawn.
class Rpc {
  public:
    static Result<std::unique_ptr<Rpc>> spawn(const Path& exe, std::vector<std::string> args, const Path& cwd, ms timeout) {
        args.insert(args.begin(), {"--mode", "rpc"});
        auto proc = runtime::Process::spawn({.program = exe, .args = std::move(args), .cwd = cwd, .in = runtime::Stdio::pipe});
        if (!proc) return fail(Errc::io, "starting " + exe.string() + ": " + proc.error().to_string());
        std::unique_ptr<Rpc> rpc(new Rpc(std::move(*proc), timeout));
        for (;;) {
            auto frame = rpc->frame();
            if (!frame) return std::unexpected(std::move(frame.error()));
            if (const auto* t = str_field(*frame, "type"); t && *t == "ready") {
                rpc->ready_ = std::move(*frame);
                return rpc;
            }
        }
    }
    ~Rpc() {
        proc_->kill_tree();
        out_.join();
        err_.join();
    }
    Rpc(const Rpc&) = delete;
    Rpc& operator=(const Rpc&) = delete;

    [[nodiscard]] const Json& ready() const { return ready_; }

    // Command `type` with `fields`; the response's `data`.
    Result<Json> request(std::string_view type, json::Object fields = {}) {
        const auto id = "g" + std::to_string(next_++);
        Json cmd(std::move(fields));
        cmd.set("type", type);
        cmd.set("id", id);
        if (auto w = proc_->write(json::dump(cmd) + "\n"); !w) return fail(Errc::closed, std::string(type) + ": " + w.error().to_string());
        for (;;) {
            auto frame = this->frame();
            if (!frame) return fail(frame.error().code, std::string(type) + ": " + frame.error().msg);
            const auto* t = str_field(*frame, "type");
            const auto* fid = str_field(*frame, "id");
            if (!t || *t != "response" || !fid || *fid != id) continue;
            const auto* ok = frame->find("success");
            if (!ok || !ok->as_bool() || !*ok->as_bool()) {
                const auto* e = str_field(*frame, "error");
                return fail(Errc::rejected, std::string(type) + ": " + (e ? *e : std::string("failed")));
            }
            const auto* data = frame->find("data");
            return data && !data->is_null() ? *data : Json(json::Object{});
        }
    }

  private:
    Rpc(runtime::Process proc, ms timeout) : proc_(std::move(proc)), deadline_(std::chrono::steady_clock::now() + timeout), timeout_(timeout) {
        out_ = std::thread([this] { pump(true); });
        err_ = std::thread([this] { pump(false); });
    }

    void pump(bool out) {
        std::array<char, 8192> buf{};
        std::string partial;
        for (;;) {
            auto n = out ? proc_->read_out(buf) : proc_->read_err(buf);
            const std::lock_guard lock(mutex_);
            if (!n || *n == 0) {
                (out ? out_done_ : err_done_) = true;
                cv_.notify_all();
                return;
            }
            if (!out) {
                stderr_.append(buf.data(), *n);
                continue;
            }
            partial.append(buf.data(), *n);
            for (auto nl = partial.find('\n'); nl != std::string::npos; nl = partial.find('\n')) {
                lines_.push_back(partial.substr(0, nl));
                partial.erase(0, nl + 1);
            }
            cv_.notify_all();
        }
    }

    // The next JSON frame; non-JSON lines are skipped. At the end of stdout the error carries stderr.
    Result<Json> frame() {
        std::unique_lock lock(mutex_);
        for (;;) {
            if (!cv_.wait_until(lock, deadline_, [&] { return !lines_.empty() || out_done_; }))
                return fail(Errc::timeout, "omp did not answer within " + std::to_string(timeout_.count()) + " ms");
            if (lines_.empty()) {
                cv_.wait_until(lock, deadline_, [&] { return err_done_; });
                return fail(Errc::closed, "omp exited: " + std::string(trim(stderr_)));
            }
            auto line = std::move(lines_.front());
            lines_.pop_front();
            if (trim(line).empty()) continue;
            if (auto parsed = json::parse(line); parsed && parsed->is_object()) return std::move(*parsed);
        }
    }

    std::optional<runtime::Process> proc_;
    std::chrono::steady_clock::time_point deadline_;
    ms timeout_;
    Json ready_;
    std::uint64_t next_ = 1;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::string> lines_;
    std::string stderr_;
    bool out_done_ = false, err_done_ = false;
    std::thread out_, err_;
};

// ---- session files ----

Result<std::vector<Json>> parse_lines(std::string_view text) {
    std::vector<Json> out;
    for (auto line : lines(text)) {
        if (trim(line).empty()) continue;
        auto parsed = json::parse(line);
        if (!parsed) return fail(Errc::parse, "invalid session line: " + parsed.error().to_string());
        out.push_back(std::move(*parsed));
    }
    return out;
}

std::optional<std::string_view> entry_id(const Json& entry) {
    if (const auto* id = str_field(entry, "id")) return *id;
    return std::nullopt;
}

// Tree entries: every line with an id but the header and title.
bool is_entry(const Json& line) {
    if (!line.find("id")) return false;
    const auto* t = str_field(line, "type");
    return !(t && (*t == "session" || *t == "title"));
}

std::string kind(const Json& e) {
    const auto* t = str_field(e, "type");
    return t ? *t : "?";
}

std::string short_text(const Json& value) {
    auto text = json::dump(value);
    std::size_t chars = 0;
    for (std::size_t at = 0; at < text.size(); ++at) {
        if ((static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) continue;
        if (chars++ == 80) return text.substr(0, at) + "…";
    }
    return text;
}

// A line for every place `actual` lacks what `expected` holds; objects may add keys, arrays match element-wise.
void subset_diff(const Json& expected, const Json& actual, const std::string& path, std::vector<std::string>& out) {
    const auto* want = expected.as_object();
    if (want && actual.as_object()) {
        for (const auto& [key, value] : *want) {
            const auto at = path + "." + key;
            if (const auto* found = actual.find(key)) subset_diff(value, *found, at, out);
            else out.push_back("- " + at + ": missing (was " + short_text(value) + ")");
        }
        return;
    }
    const auto* wa = expected.as_array();
    const auto* ha = actual.as_array();
    if (wa && ha && wa->size() == ha->size()) {
        for (std::size_t i = 0; i < wa->size(); ++i) subset_diff((*wa)[i], (*ha)[i], path + "[" + std::to_string(i) + "]", out);
        return;
    }
    if (up::json_equal(expected, actual)) return;
    out.push_back("~ " + path + ": " + short_text(expected) + " -> " + short_text(actual));
}

// Differences by id: added fields pass; missing, changed and extra entries don't.
std::vector<std::string> diff_entries(const std::vector<Json>& expected, const std::vector<Json>& actual) {
    std::map<std::string_view, const Json*> actual_by_id;
    for (const auto& e : actual)
        if (auto id = entry_id(e)) actual_by_id.emplace(*id, &e);
    std::vector<std::string> out;
    std::set<std::string_view> expected_ids;
    for (const auto& entry : expected) {
        const auto id = std::string(entry_id(entry).value_or("?"));
        if (auto eid = entry_id(entry)) expected_ids.insert(*eid);
        auto found = actual_by_id.find(id);
        if (found == actual_by_id.end()) out.push_back("- entry " + id + " (" + kind(entry) + ") missing");
        else subset_diff(entry, *found->second, id, out);
    }
    for (const auto& e : actual) {
        auto id = entry_id(e);
        if (id && !expected_ids.contains(*id)) out.push_back("+ entry " + std::string(*id) + " (" + kind(e) + ") unexpected");
    }
    return out;
}

// Ids from the root to `leaf`.
std::set<std::string_view> branch_ids(const std::vector<Json>& entries, std::optional<std::string_view> leaf) {
    std::map<std::string_view, const Json*> by_id;
    for (const auto& e : entries)
        if (auto id = entry_id(e)) by_id.emplace(*id, &e);
    std::set<std::string_view> path;
    for (auto at = leaf; at;) {
        auto found = by_id.find(*at);
        if (found == by_id.end() || !path.insert(*at).second) break;
        at.reset();
        if (const auto* parent = str_field(*found->second, "parentId")) at = *parent;
    }
    return path;
}

// ---- probes ----

// omp resumed on a golden session in its own directory, which must outlive it.
struct Resumed {
    runtime::TempDir dir;
    Path file;
    std::unique_ptr<Rpc> rpc;
};

Result<Resumed> resume(const Path& exe, const Golden& golden, ms timeout) {
    auto dir = workdir();
    if (!dir) return std::unexpected(dir.error());
    const auto sessions = dir->path() / "sessions";
    std::error_code ec;
    std::filesystem::create_directories(sessions, ec);
    if (ec) return fail(Errc::io, "creating " + sessions.string() + ": " + ec.message());
    auto parsed = parse_lines(golden.jsonl);
    if (!parsed) return std::unexpected(parsed.error());
    std::string text;
    for (auto& line : *parsed) {
        if (const auto* t = str_field(line, "type"); t && *t == "session") line.set("cwd", dir->path().string());
        text += json::dump(line) + "\n";
    }
    auto file = sessions / (std::string(golden.name) + ".jsonl");
    if (std::ofstream out(file, std::ios::binary | std::ios::trunc); !(out << text) || !out.flush())
        return fail(Errc::io, "writing " + file.string());
    std::vector<std::string> args(QUIET.begin(), QUIET.end());
    args.insert(args.end(), {"--session-dir", sessions.string(), "--resume", file.string()});
    auto rpc = Rpc::spawn(exe, std::move(args), dir->path(), timeout);
    if (!rpc) return std::unexpected(rpc.error());
    return Resumed{std::move(*dir), std::move(file), std::move(*rpc)};
}

// Forks the resumed session; the lines of the file the fork wrote.
Result<std::vector<Json>> fork(const Resumed& resumed) {
    if (auto forked = resumed.rpc->request("fork"); !forked) return std::unexpected(forked.error());
    auto state = resumed.rpc->request("get_state");
    if (!state) return std::unexpected(state.error());
    const auto* file = str_field(*state, "sessionFile");
    if (!file) return fail(Errc::protocol, "get_state after fork has no sessionFile");
    if (Path(*file) == resumed.file) return fail(Errc::protocol, "fork did not switch to a new session file");
    std::ifstream in(*file, std::ios::binary);
    if (!in) return fail(Errc::io, "reading forked " + *file);
    return parse_lines(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
}

// Reads `golden` back and forks it; a failure per test that differs.
Result<std::vector<up::ContractFailure>> round_trip(const Path& exe, const Golden& golden, ms timeout) {
    auto expected = parse_lines(golden.jsonl);
    if (!expected) return std::unexpected(expected.error());
    std::erase_if(*expected, [](const Json& l) { return !is_entry(l); });
    auto resumed = resume(exe, golden, timeout);
    if (!resumed) return std::unexpected(resumed.error());
    auto data = resumed->rpc->request("get_entries");
    if (!data) return std::unexpected(data.error());
    auto forked = fork(*resumed);
    if (!forked) return std::unexpected(forked.error());
    const auto* entries = data->find("entries");
    const auto* read = entries ? entries->as_array() : nullptr;
    if (!read) return fail(Errc::protocol, "get_entries has no entries");
    std::optional<std::string_view> leaf, expected_leaf;
    if (const auto* l = str_field(*data, "leafId")) leaf = *l;
    if (!expected->empty()) expected_leaf = entry_id(expected->back());

    std::vector<up::ContractFailure> failures;
    auto check = [&](std::string_view test, const std::vector<std::string>& diff) {
        if (diff.empty()) return;
        std::string joined;
        for (const auto& d : diff) joined += (joined.empty() ? "" : "\n") + d;
        failures.push_back({std::string(golden.name) + ": " + std::string(test), std::move(joined)});
    };
    check("read back", diff_entries(*expected, *read));
    if (leaf != expected_leaf)
        check("leaf", {"- leaf " + std::string(expected_leaf.value_or("none")), "+ leaf " + std::string(leaf.value_or("none"))});
    // A fork must carry the active branch; it may carry the other branches too, unchanged.
    std::erase_if(*forked, [](const Json& l) { return !is_entry(l); });
    auto keep = branch_ids(*expected, expected_leaf);
    for (const auto& e : *forked)
        if (auto id = entry_id(e)) keep.insert(*id);
    std::vector<Json> expected_fork;
    for (const auto& e : *expected)
        if (auto id = entry_id(e); id && keep.contains(*id)) expected_fork.push_back(e);
    check("fork round trip", diff_entries(expected_fork, *forked));
    return failures;
}

// The tool omp names when refusing `--tools`.
std::optional<std::string> refused_tool(std::string_view text) {
    constexpr std::array<std::string_view, 2> MARKERS{"Unknown tool in --tools:", "Built-in tool unavailable in this session:"};
    for (auto line : lines(text)) {
        for (auto marker : MARKERS) {
            const auto at = line.find(marker);
            if (at == std::string_view::npos) continue;
            auto name = trim(line.substr(at + marker.size()));
            while (name.ends_with('.')) name.remove_suffix(1);
            name = trim(name);
            if (!name.empty() && name.find_first_of(" \t\r\n\v\f") == std::string_view::npos) return std::string(name);
            break;
        }
    }
    return std::nullopt;
}

// Schemas of the tools in `wanted` the version has: each refusal names one it lacks, dropped before a retry.
Result<std::vector<up::ToolSchema>> tools(const Path& exe, std::vector<std::string> wanted, ms timeout) {
    auto dir = workdir();
    if (!dir) return std::unexpected(dir.error());
    while (!wanted.empty()) {
        std::string list;
        for (const auto& t : wanted) list += (list.empty() ? "" : ",") + t;
        auto rpc = Rpc::spawn(exe, {"--no-session", "--tools", list}, dir->path(), timeout);
        if (rpc) {
            auto state = (*rpc)->request("get_state");
            if (!state) return std::unexpected(state.error());
            const auto* dump = state->find("dumpTools");
            const auto* listed = dump ? dump->as_array() : nullptr;
            if (!listed) return fail(Errc::protocol, "get_state has no dumpTools");
            std::vector<up::ToolSchema> out;
            for (const auto& tool : *listed) {
                const auto* name = str_field(tool, "name");
                if (!name) return fail(Errc::protocol, "dumpTools entry without a name");
                const auto* params = tool.find("parameters");
                out.push_back(up::ToolSchema{*name, params ? *params : Json(json::Object{{"type", "object"}})});
            }
            return out;
        }
        auto tool = rpc.error().code == Errc::closed ? refused_tool(rpc.error().msg) : std::nullopt;
        if (!tool || std::ranges::find(wanted, *tool) == wanted.end())
            return fail(rpc.error().code, "omp refused to start: " + rpc.error().msg);
        std::erase(wanted, *tool);
    }
    return std::vector<up::ToolSchema>{};
}

Result<std::uint32_t> session_version(const Path& exe, ms timeout) {
    auto resumed = resume(exe, GOLDENS[0], timeout);
    if (!resumed) return std::unexpected(resumed.error());
    auto forked = fork(*resumed);
    if (!forked) return std::unexpected(forked.error());
    auto header = std::ranges::find_if(*forked, [](const Json& l) {
        const auto* t = str_field(l, "type");
        return t && *t == "session";
    });
    if (header == forked->end()) return fail(Errc::protocol, "forked session file has no session header");
    const auto* v = header->find("version");
    const auto version = v ? v->as_u64() : std::nullopt;
    if (!version) return fail(Errc::protocol, "session header has no version");
    if (*version > UINT32_MAX) return fail(Errc::protocol, "session version " + std::to_string(*version) + " out of range");
    return static_cast<std::uint32_t>(*version);
}

Result<up::ConfigSchema> config_keys(const Path& exe, ms timeout) {
    auto dir = workdir();
    if (!dir) return std::unexpected(dir.error());
    auto out = runtime::run({.program = exe, .args = {"config", "list", "--json"}, .cwd = dir->path()}, {}, timeout);
    if (!out) return fail(out.error().code, "config list: " + out.error().to_string());
    if (!out->status.ok()) return fail(Errc::io, "config list: " + out->status.to_string() + ": " + first_line(out->err));
    auto parsed = json::parse(out->out);
    const auto* map = parsed ? parsed->as_object() : nullptr;
    if (!map) return fail(Errc::parse, "config list is not a JSON object");
    up::ConfigSchema schema;
    for (const auto& [key, info] : *map) {
        schema.keys.insert(key);
        if (const auto* t = str_field(info, "type"); t && *t == "record") schema.open.insert(key);
    }
    return schema;
}

// The `ready` frame of `--mode rpc --no-session`; nothing is sent, so no model is called.
Result<std::vector<std::uint32_t>> protocol_versions(const Path& exe, ms timeout) {
    auto dir = workdir();
    if (!dir) return std::unexpected(dir.error());
    auto rpc = Rpc::spawn(exe, {"--no-session"}, dir->path(), timeout);
    if (!rpc) return std::unexpected(rpc.error());
    std::vector<std::uint32_t> offered;
    if (const auto* list = (*rpc)->ready().find("supportedProtocolVersions"); list && list->as_array())
        for (const auto& v : *list->as_array())
            if (auto n = v.as_u64(); n && *n <= UINT32_MAX) offered.push_back(static_cast<std::uint32_t>(*n));
    if (offered.empty()) {
        const auto* v = (*rpc)->ready().find("protocolVersion");
        offered.push_back(static_cast<std::uint32_t>(v && v->as_u64() ? *v->as_u64() : 1));
    }
    return offered;
}

Result<std::vector<up::ContractFailure>> contract(const Path& exe, ms timeout) {
    std::vector<up::ContractFailure> failures;
    for (const auto& golden : GOLDENS) {
        auto result = round_trip(exe, golden, timeout);
        if (!result) return fail(result.error().code, std::string(golden.name) + ": " + result.error().to_string());
        std::ranges::move(*result, std::back_inserter(failures));
    }
    return failures;
}

// One `@smol` oneshot of `reviewer` over the changelog, its reply parsed strictly.
Result<up::ChangelogReview> review(const Path& reviewer, const std::string& changelog, ms timeout) {
    const auto cwd = std::filesystem::temp_directory_path();
    std::vector<std::string> args{"-p", "--mode", "text", "--no-session", "--no-tools", "--model", "@smol"};
    args.insert(args.end(), QUIET.begin(), QUIET.end());
    auto out = runtime::run({.program = reviewer, .args = std::move(args), .cwd = cwd}, std::string(up::REVIEW_PROMPT) + changelog, timeout);
    if (!out) return fail(out.error().code, "changelog review: " + out.error().to_string());
    if (!out->status.ok()) return fail(Errc::io, "changelog review: " + out->status.to_string() + ": " + first_line(out->err));
    return up::parse_review(out->out);
}

} // namespace

up::GateProbes gate_probes(ms timeout) {
    std::vector<std::string> used;
    for (const auto& [name, _] : up::OmpGates::defaults().used_tools) used.push_back(name);
    return {
        .tools = [used, timeout](const Path& exe) { return tools(exe, used, timeout); },
        .session_version = [timeout](const Path& exe) { return session_version(exe, timeout); },
        .config_keys = [timeout](const Path& exe) { return config_keys(exe, timeout); },
        .protocol_versions = [timeout](const Path& exe) { return protocol_versions(exe, timeout); },
        .contract = [timeout](const Path& exe) { return contract(exe, timeout); },
        .review = [timeout](const Path& reviewer, const std::string& changelog) { return review(reviewer, changelog, timeout); },
    };
}

std::vector<up::PeerStanding> peer_standings(const p2p::Node& node, const up::Version& version) {
    std::vector<up::PeerInfo> peers;
    for (const auto& peer : node.peers()) {
        // Without a hello there is nothing to compare.
        if (peer.protocols.empty()) continue;
        std::optional<up::Version> app_version;
        if (peer.app_version) {
            std::string_view v = trim(*peer.app_version);
            if (v.starts_with('v')) v.remove_prefix(1);
            if (auto parsed = up::Version::parse(v)) app_version = std::move(*parsed);
        }
        peers.push_back(up::PeerInfo{peer.key.to_string(), peer.name, std::move(app_version), peer.protocols});
    }
    return up::classify(version, p2p::local_protocols(), peers);
}

} // namespace loa::ui
