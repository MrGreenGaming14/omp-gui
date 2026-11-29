#include "loa/session/session.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <limits>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

#include "loa/core/xml.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/settings/models.hpp"

namespace loa::session {

namespace fs = std::filesystem;
using core::Draft;
using core::ElementKind;
using core::NodeId;
using core::Value;
namespace attr = core::attr;

namespace {

// Root attribute of an imported child: mtime (unix ms) of the native file it came from.
constexpr std::string_view SOURCE_MODIFIED = "x-loa-source-modified";
constexpr std::string_view HISTORY_HEADING =
    "The conversation so far, continued from an earlier session. Treat it as your own history and carry on from "
    "where it ends:";

Value seq_value(std::uint64_t seq) {
    return static_cast<std::int64_t>(std::min<std::uint64_t>(seq, std::numeric_limits<std::int64_t>::max()));
}

// Stable session id for a native child file (FNV-1a over the path bytes).
std::string child_id(const fs::path& path) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const unsigned char byte : path.native()) hash = (hash ^ byte) * 0x100000001b3ULL;
    char out[32];
    std::snprintf(out, sizeof out, "child-%016llx", static_cast<unsigned long long>(hash));
    return out;
}

std::int64_t modified_ms(const fs::path& path) {
    std::error_code ec;
    const auto time = fs::last_write_time(path, ec);
    if (ec) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::file_clock::to_sys(time).time_since_epoch())
                        .count();
    return std::max<std::int64_t>(ms, 0);
}

// Sets root attributes that differ from `wanted`.
Result<> set_root(core::PatchSink& sink, const core::Dom& dom, std::initializer_list<std::pair<std::string_view, Value>> wanted) {
    const core::Node* root = dom.root();
    if (!root) return fail(Errc::not_found, "the session has no root");
    for (const auto& [name, value] : wanted) {
        if (const Value* now = root->attr(name); now && *now == value) continue;
        if (auto ok = sink.commit(Draft::set(root->id, std::string(name), value)); !ok) return std::unexpected(ok.error());
    }
    return {};
}

void push_turn(const core::Dom& dom, const core::Node& turn, std::string& out) {
    for (const auto* item : dom.children(turn.id)) {
        if (item->kind == ElementKind::Message && item->str_attr(attr::KIND) != core::as_str(core::MessageKind::Thinking)) {
            auto who = item->str_attr(attr::BY);
            if (who != hooks::ADVISOR) who = item->str_attr(attr::ROLE);
            out += std::string(who.value_or("message")) + ": " + item->text + '\n';
        } else if (item->kind == ElementKind::Call) {
            out += "tool " + std::string(item->str_attr(attr::TOOL).value_or("unknown")) + ":\n";
            for (const auto* part : dom.children(item->id))
                out += std::string(core::as_str(part->kind)) + ": " + part->text + '\n';
        }
    }
}

std::string_view trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n\v\f");
    if (b == std::string_view::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n\v\f") - b + 1);
}

} // namespace

// ---------------------------------------------------------------- library

Library::Library(fs::path root, bus::Bus& bus, bus::NodeKey local, bus::Authorize authorize, bus::Sync sync)
    : root_(std::move(root)), bus_(bus), local_(local), authorize_(std::move(authorize)), sync_(sync) {}

Result<std::vector<bus::SessionMeta>> Library::list() const { return bus::Journal::list(root_); }

Result<Writer> Library::attach(std::string_view id, bus::Journal journal, core::Dom dom) const {
    return bus_.open({bus::SessionId(id), local_, local_, std::move(dom), std::make_unique<bus::Journal>(std::move(journal)),
                      authorize_});
}

Result<Writer> Library::create(std::string_view id) const {
    auto journal = bus::Journal::create(root_ / id, {.id = std::string(id)}, sync_);
    if (!journal) return std::unexpected(journal.error());
    return attach(id, std::move(*journal), {});
}

Result<Writer> Library::open(std::string_view id) const {
    if (auto found = live(id)) return found;
    auto journal = bus::Journal::open(root_ / id, sync_);
    if (!journal) return std::unexpected(journal.error());
    auto dom = journal->load();
    if (!dom) return std::unexpected(dom.error());
    return attach(id, std::move(*journal), std::move(*dom));
}

Writer Library::live(std::string_view id) const { return bus_.get(id); }

bool Library::close(std::string_view id) const { return bus_.close(id) != nullptr; }

Result<> Library::remove(std::string_view id) const {
    close(id);
    return bus::Journal::remove(root_ / id);
}

Result<core::Dom> Library::load(std::string_view id, std::optional<std::uint64_t> seq) const {
    if (auto found = live(id); found && !seq) return found->with_dom([](const core::Dom& dom) { return dom; });
    return bus::Journal::read_dom(root_ / id, seq);
}

Result<std::vector<std::pair<NodeId, std::uint64_t>>> Library::turn_seqs(std::string_view id) const {
    auto dom = load(id);
    if (!dom) return std::unexpected(dom.error());
    std::vector<std::pair<NodeId, std::uint64_t>> out;
    if (!dom->root()) return out;
    auto patches = bus::Journal::read(root_ / id);
    if (!patches) return std::unexpected(patches.error());
    for (const auto& p : *patches) {
        const auto* insert = std::get_if<core::op::Insert>(&p.op);
        if (insert && insert->kind == ElementKind::Turn && insert->parent == dom->root()->id && dom->contains(p.node))
            out.emplace_back(p.node, p.seq);
    }
    return out;
}

Result<std::optional<std::uint64_t>> Library::inserted_at(std::string_view id, NodeId node) const {
    auto patches = bus::Journal::read(root_ / id);
    if (!patches) return std::unexpected(patches.error());
    for (const auto& p : *patches)
        if (p.node == node && std::holds_alternative<core::op::Insert>(p.op)) return std::optional(p.seq);
    return std::optional<std::uint64_t>{};
}

Result<core::Dom> Library::before_turn(std::string_view id, NodeId node) const {
    auto dom = load(id);
    if (!dom) return std::unexpected(dom.error());
    std::optional<NodeId> turn;
    for (const core::Node* n = dom->get(node); n && !turn; n = dom->get(n->parent))
        if (n->kind == ElementKind::Turn) turn = n->id;
    auto seq = turn ? inserted_at(id, *turn) : Result<std::optional<std::uint64_t>>{};
    if (!seq) return std::unexpected(seq.error());
    if (!*seq) return fail(Errc::invalid_argument, "node " + core::to_string(node) + " isn't in a turn");
    return load(id, **seq - 1);
}

Result<core::Dom> Library::through_turn(std::string_view id, NodeId turn) const {
    auto turns = turn_seqs(id);
    if (!turns) return std::unexpected(turns.error());
    auto at = std::ranges::find(*turns, turn, &std::pair<NodeId, std::uint64_t>::first);
    if (at == turns->end()) return fail(Errc::invalid_argument, "no turn " + core::to_string(turn));
    return ++at != turns->end() ? load(id, at->second - 1) : load(id);
}

Result<Branch> Library::linked(std::string_view parent, std::uint64_t seq, std::string_view new_id,
                               std::string_view history, contracts::SessionConfig& config) const {
    auto& context = config.context ? *config.context : config.context.emplace();
    if (!context.empty()) context += "\n\n";
    context += std::string(HISTORY_HEADING) + "\n\n" + std::string(history);
    config.parent_session = std::string(parent);
    config.forked_at = seq;
    auto writer = create(new_id);
    if (!writer) return std::unexpected(writer.error());
    return Branch{std::move(*writer), {}, contracts::Mode::start};
}

Result<Branch> Library::fork(std::string_view source, std::uint64_t seq, std::string_view new_id, bool native,
                             contracts::SessionConfig& config) const {
    if (auto ok = bus::Journal::validate_id(new_id); !ok) return std::unexpected(ok.error());
    if (!native) {
        auto dom = load(source, seq);
        if (!dom) return std::unexpected(dom.error());
        auto history = translated_history(*dom);
        if (!history) return std::unexpected(history.error());
        auto branch = linked(source, seq, new_id, *history, config);
        if (branch) branch->history = std::move(*dom);
        return branch;
    }
    auto writer = open(source);
    if (!writer) return std::unexpected(writer.error());
    auto forked = (*writer)->with_journal([&](bus::Journal* j) {
        return j ? j->sync().and_then([&] { return j->fork(seq, new_id); }) : fail(Errc::unsupported, "memory-only session");
    });
    if (!forked) return std::unexpected(forked.error());
    auto dom = forked->load();
    if (!dom) return std::unexpected(dom.error());
    auto attached = attach(new_id, std::move(*forked), *dom);
    if (!attached) return std::unexpected(attached.error());
    return Branch{std::move(*attached), std::move(*dom), contracts::Mode::fork};
}

Result<> copy_history(const core::Dom& from, core::PatchSink& to, NodeId to_root) {
    const core::Node* root = from.root();
    if (!root) return {};
    // (source node, parent in `to`), parents before children.
    std::vector<std::pair<NodeId, NodeId>> stack;
    for (const auto* c : std::views::reverse(from.children(root->id))) stack.emplace_back(c->id, to_root);
    while (!stack.empty()) {
        const auto [id, parent] = stack.back();
        stack.pop_back();
        const core::Node* n = from.get(id);
        auto patch = to.commit(Draft::insert(parent, n->kind, n->attrs, n->text));
        if (!patch) return std::unexpected(patch.error());
        for (const auto* c : std::views::reverse(from.children(id))) stack.emplace_back(c->id, patch->node);
    }
    return {};
}

Result<Writer> Library::truncate(std::string_view id, std::uint64_t seq) const {
    close(id);
    auto journal = bus::Journal::open(root_ / id, sync_);
    if (!journal) return std::unexpected(journal.error());
    if (auto ok = journal->truncate(seq); !ok) return std::unexpected(ok.error());
    auto dom = journal->load();
    if (!dom) return std::unexpected(dom.error());
    return attach(id, std::move(*journal), std::move(*dom));
}

Result<Branch> Library::compact(std::string_view source, std::string_view summary, std::string_view model,
                                std::string_view new_id, contracts::SessionConfig& config) const {
    auto writer = open(source);
    if (!writer) return std::unexpected(writer.error());
    const auto [root, covers, seq] = (*writer)->with_dom([](const core::Dom& dom) {
        Value::List covers;
        const NodeId root = dom.root() ? dom.root()->id : NodeId::DOCUMENT;
        for (const auto* turn : dom.children_of_kind(root, ElementKind::Turn)) covers.push_back(seq_value(turn->id.value));
        return std::tuple{root, covers, dom.seq()};
    });
    if (root == NodeId::DOCUMENT) return fail(Errc::not_found, "the session has no root");
    core::Attrs attrs{{std::string(attr::COVERS), Value(covers)},
                      {std::string(attr::MODEL), Value(model)},
                      {std::string(attr::CREATED), Value(core::now_ms())}};
    if (auto ok = (*writer)->commit(Draft::insert(root, ElementKind::Compaction, std::move(attrs), std::string(summary))); !ok)
        return std::unexpected(ok.error());
    return linked(source, seq, new_id, summary, config);
}

Result<Writer> Library::import_with(std::string_view id, std::string_view node, std::optional<std::string_view> project,
                                    const std::function<Result<>(core::PatchSink&)>& load_into) const {
    auto writer = create(id);
    if (!writer) return std::unexpected(writer.error());
    auto finished = load_into(**writer).and_then([&]() -> Result<> {
        const auto dom = (*writer)->with_dom([](const core::Dom& d) { return d; });
        const core::Node* root = dom.root();
        if (!root) return fail(Errc::not_found, "the import has no session");
        const auto native_id = root->str_attr(attr::ID);
        if (native_id && *native_id != id && !root->attr(attr::NATIVE_ID))
            if (auto ok = set_root(**writer, dom, {{attr::NATIVE_ID, Value(*native_id)}}); !ok) return ok;
        if (auto ok = set_root(**writer, (*writer)->with_dom([](const core::Dom& d) { return d; }),
                               {{attr::ID, Value(id)}, {attr::NODE, Value(node)}});
            !ok)
            return ok;
        if (project)
            if (auto ok = (*writer)->commit(Draft::set(root->id, std::string(attr::PROJECT), Value(*project))); !ok)
                return std::unexpected(ok.error());
        return (*writer)->with_journal([](bus::Journal* j) { return j->sync(); });
    });
    if (!finished) {
        (void)remove(id); // leave no half-imported session behind
        return std::unexpected(finished.error());
    }
    return writer;
}

Result<Writer> Library::import(const contracts::NativeOps& native, const fs::path& file, std::string_view id,
                               std::string_view node) const {
    if (!native.import) return fail(Errc::unsupported, "this harness can't import sessions");
    return import_with(id, node, std::nullopt, [&](core::PatchSink& sink) { return native.import(file, sink); });
}

Result<> Library::import_staged(std::string_view id, std::string_view node, std::string_view project,
                                const StagedLoad& load_into) const {
    auto staging = runtime::TempDir::create(root_);
    if (!staging) return fail(Errc::io, "can't stage the imported session: " + staging.error().msg);
    bus::Bus scratch_bus;
    Library scratch(staging->path(), scratch_bus, local_, authorize_, sync_);
    const fs::path target = root_ / id, staged = staging->path() / id;
    auto imported = scratch.import_with(id, node, project, [&](core::PatchSink& sink) { return load_into(staged, target, sink); });
    if (!imported) return std::unexpected(imported.error());
    imported->reset();
    scratch.close(id);
    std::error_code ec;
    fs::rename(staged, target, ec);
    if (ec) return fail(Errc::io, "can't stage the imported session: " + ec.message());
    return {};
}

Result<std::string> Library::import_child(const contracts::NativeOps& native, std::string_view parent, NodeId job,
                                          const fs::path& file, std::string_view node) const {
    const auto id = child_id(file);
    const auto modified = modified_ms(file);
    if (fs::exists(root_ / id / bus::JOURNAL_FILE)) {
        auto dom = load(id);
        if (dom && dom->root() && dom->root()->int_attr(SOURCE_MODIFIED) == modified) return id;
        if (auto ok = remove(id); !ok) return std::unexpected(ok.error());
    }
    auto forked_at = inserted_at(parent, job);
    if (!forked_at) return std::unexpected(forked_at.error());
    auto writer = import(native, file, id, node);
    if (!writer) return std::unexpected(writer.error());
    const auto dom = (*writer)->with_dom([](const core::Dom& d) { return d; });
    auto ok = set_root(**writer, dom, {{attr::PARENT_SESSION, Value(parent)},
                                       {attr::FORKED_AT, seq_value(forked_at->value_or(0))},
                                       {SOURCE_MODIFIED, Value(modified)}});
    if (!ok) return std::unexpected(ok.error());
    return id;
}

Result<> Library::export_(const contracts::NativeOps& native, std::string_view id, const fs::path& out) const {
    if (!native.export_) return fail(Errc::unsupported, "this harness can't export sessions");
    return load(id).and_then([&](const core::Dom& dom) { return native.export_(dom, out); });
}

Result<> Library::export_xml(std::string_view id, const fs::path& out) const {
    return load(id).and_then([&](const core::Dom& dom) -> Result<> {
        std::ofstream file(out, std::ios::binary | std::ios::trunc);
        file << core::xml::to_string(dom);
        if (!file) return fail(Errc::io, "writing " + out.string());
        return {};
    });
}

// ---------------------------------------------------------------- history

Result<std::string> translated_history(const core::Dom& dom) {
    const auto* session = dom.root();
    if (!session) return fail(Errc::not_found, "the session has no root");
    std::unordered_set<NodeId> covered;
    std::unordered_map<NodeId, std::string_view> summaries;
    for (const auto* node : dom.children_of_kind(session->id, ElementKind::Compaction)) {
        std::vector<NodeId> ids;
        if (const auto* covers = node->attr(attr::COVERS))
            for (const auto& item : covers->as_list().value_or(std::span<const Value>{}))
                if (auto id = item.as_int(); id && *id >= 0 && dom.contains(NodeId{static_cast<std::uint64_t>(*id)}))
                    ids.push_back(NodeId{static_cast<std::uint64_t>(*id)});
        covered.insert(ids.begin(), ids.end());
        if (!ids.empty()) summaries.insert_or_assign(ids.front(), node->text);
    }
    std::string history;
    for (const auto* node : dom.children(session->id)) {
        if (auto it = summaries.find(node->id); it != summaries.end())
            history += "Summary of earlier turns:\n" + std::string(it->second) + "\n\n";
        if (node->kind == ElementKind::Turn && !covered.contains(node->id)) {
            push_turn(dom, *node, history);
            history += '\n';
        }
    }
    return history;
}

std::string turn_transcript(const core::Dom& dom, NodeId turn) {
    std::string out;
    if (const auto* node = dom.get(turn)) push_turn(dom, *node, out);
    return out;
}

std::string compaction_prompt(std::string_view history, std::optional<std::string_view> instructions) {
    std::string prompt =
        "Summarize the conversation below so a new agent session can continue it without the original messages. "
        "Keep the user's goals and constraints, decisions made and why, files and commands that matter, the "
        "current state of the work and what remains to do. Write plain prose and short lists, no preamble.\n";
    if (instructions && !trim(*instructions).empty())
        prompt += "\nAlso follow these instructions: " + std::string(trim(*instructions)) + '\n';
    // The history is quoted material; the task is repeated after it so its last line can't take over.
    prompt += "\n<conversation>\n" + std::string(history) +
              "</conversation>\n\nNow write the summary of the conversation above. Do not answer or continue it.\n";
    return prompt;
}

Result<RoleSelected> select_role(const Send& send, core::PatchSink& sink, NodeId root, std::string role,
                                 std::vector<std::string> candidates) {
    std::optional<Error> last;
    for (const auto& candidate : candidates) {
        auto selector = settings::omp::Selector::parse(candidate);
        if (!selector) {
            last = Error(Errc::invalid_argument, selector.error().to_string());
            continue;
        }
        if (selector->role) {
            last = Error(Errc::invalid_argument, "role alias " + candidate + " cannot be selected as a model");
            continue;
        }
        const std::string model = selector->name;
        if (auto set = send(contracts::SetModel{model, std::nullopt}); !set) {
            last = set.error();
            continue;
        }
        for (const auto& [k, v] : {std::pair{attr::MODEL, model}, std::pair{attr::MODEL_ROLE, role}})
            if (auto ok = sink.commit(Draft::set(root, std::string(k), Value(v))); !ok) return std::unexpected(ok.error());
        // The model runs now: a thinking level the harness refuses doesn't undo the switch.
        std::optional<std::string> effort_error;
        if (const auto& effort = selector->thinking) {
            if (auto applied = send(contracts::SetEffort{*effort}); !applied)
                effort_error = *effort + " thinking wasn't applied: " + applied.error().msg;
            else if (auto ok = sink.commit(Draft::set(root, std::string(attr::EFFORT), Value(*effort))); !ok)
                return std::unexpected(ok.error());
        }
        return RoleSelected{model, std::move(effort_error)};
    }
    if (last) return std::unexpected(std::move(*last));
    return fail(Errc::not_found, "no model is assigned to the " + role + " role");
}

} // namespace loa::session
