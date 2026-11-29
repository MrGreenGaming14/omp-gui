// omp JSONL session file to DOM.

#include <algorithm>
#include <format>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "internal.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/value.hpp"
#include "../native.hpp"
#include "loa/runtime/time.hpp"

namespace loa::harness::omp::native {

namespace json = loa::runtime::json;
using namespace loa::core;
using loa::Error;
using loa::Result;
using namespace detail;

namespace {

// Session file version this module reads and writes.
constexpr std::uint64_t VERSION = 3;

// One non-blank, valid JSON object line of the file.
struct Line {
    std::int64_t line = 0; // position among the file's valid lines
    std::string raw; // as it goes back out: verbatim, or re-serialized after a migration
    json::Object json;
    bool changed = false; // a migration changed `json`, so `raw` must be rebuilt
    std::int64_t ts = 0;
};

// The member `key` (the last one, as serde_json keeps for duplicate keys).
const json::Value* get(const json::Object& map, std::string_view key) {
    auto it = std::ranges::find_if(map.rbegin(), map.rend(), [&](const auto& m) { return m.first == key; });
    return it == map.rend() ? nullptr : &it->second;
}
json::Value* get_mut(json::Object& map, std::string_view key) { return const_cast<json::Value*>(get(map, key)); }

std::optional<std::string_view> str_field(const json::Object& map, std::string_view key) {
    const json::Value* v = get(map, key);
    const std::string* s = v ? v->as_string() : nullptr;
    return s ? std::optional<std::string_view>(*s) : std::nullopt;
}
std::string string_field(const json::Object& map, std::string_view key) { return std::string(str_field(map, key).value_or("")); }

// Inserts or replaces, keeping an existing key's position (serde_json `preserve_order`).
void insert(json::Object& map, std::string_view key, json::Value value) {
    if (json::Value* slot = get_mut(map, key)) *slot = std::move(value);
    else map.emplace_back(std::string(key), std::move(value));
}

// serde_json `preserve_order` `Map::remove`: a swap remove.
void swap_remove(json::Object& map, std::string_view key) {
    auto it = std::ranges::find_if(map, [&](const auto& member) { return member.first == key; });
    if (it == map.end()) return;
    if (it != map.end() - 1) *it = std::move(map.back());
    map.pop_back();
}

// Every non-blank line that parses as a JSON object; malformed lines are skipped, as omp's
// lenient loader does.
std::vector<Line> parse_lines(std::string_view text) {
    std::vector<Line> out;
    while (!text.empty()) {
        const auto end = text.find('\n');
        std::string_view raw = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
        if (raw.ends_with('\r')) raw.remove_suffix(1);
        if (std::ranges::all_of(raw, [](unsigned char c) { return c == ' ' || (c >= '\t' && c <= '\r'); })) continue;
        auto parsed = json::parse(raw);
        if (!parsed || !parsed->as_object()) continue;
        out.push_back(Line{static_cast<std::int64_t>(out.size()), std::string(raw), std::move(*parsed->as_object())});
    }
    return out;
}

// Brings a file to version 3 the way omp's session migrations do. v1 entries get ids from
// their position among the logical entries (header at 0, so the first entry is `00000001`), a
// linear parent chain, and compaction `firstKeptEntryIndex` (which counts the header) becomes
// `firstKeptEntryId`. v2 `hookMessage` roles become `custom`.
void migrate(Line& header, std::vector<Line>& entries) {
    const json::Value* raw_version = get(header.json, "version");
    const std::optional<double> version = raw_version ? raw_version->as_f64() : std::nullopt;
    if (version && *version >= static_cast<double>(VERSION)) return;
    if (!version || *version < 2.0) {
        std::vector<std::string> ids;
        for (std::size_t i = 1; i <= entries.size(); ++i) ids.push_back(std::format("{:08x}", i));
        json::Value parent;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            Line& entry = entries[i];
            insert(entry.json, "id", ids[i]);
            insert(entry.json, "parentId", std::exchange(parent, json::Value(ids[i])));
            const json::Value* index = get(entry.json, "firstKeptEntryIndex");
            if (auto kept = index && str_field(entry.json, "type") == "compaction" ? index->as_u64() : std::nullopt) {
                if (*kept >= 1 && *kept - 1 < ids.size()) insert(entry.json, "firstKeptEntryId", ids[*kept - 1]);
                swap_remove(entry.json, "firstKeptEntryIndex");
            }
            entry.changed = true;
        }
    }
    for (Line& entry : entries) {
        json::Value* message = str_field(entry.json, "type") == "message" ? get_mut(entry.json, "message") : nullptr;
        json::Object* fields = message ? message->as_object() : nullptr;
        if (fields && str_field(*fields, "role") == "hookMessage") {
            insert(*fields, "role", "custom");
            entry.changed = true;
        }
    }
    insert(header.json, "version", json::Value(VERSION));
    header.changed = true;
}

// Indices of the entries from the root to the leaf (the last entry in the file), following
// `parentId` and stopping on a repeated id.
std::vector<std::size_t> active_path(const std::vector<Line>& entries) {
    std::unordered_map<std::string_view, std::size_t> by_id;
    for (std::size_t index = 0; index < entries.size(); ++index)
        if (auto id = str_field(entries[index].json, "id")) by_id.insert_or_assign(*id, index);
    std::vector<std::size_t> path;
    std::unordered_set<std::string_view> seen;
    std::optional<std::size_t> current;
    if (!entries.empty()) current = entries.size() - 1;
    while (current) {
        const Line& entry = entries[*current];
        if (auto id = str_field(entry.json, "id"); id && !seen.insert(*id).second) break;
        path.push_back(*current);
        current.reset();
        if (auto parent = str_field(entry.json, "parentId"))
            if (auto it = by_id.find(*parent); it != by_id.end()) current = it->second;
    }
    std::ranges::reverse(path);
    return path;
}

// Attributes of an `<ext>` that keeps `line` as its text.
Attrs ext_attrs(std::string_view kind, const Line& line) {
    return {{std::string(attr::HARNESS), detail::HARNESS}, {std::string(attr::TYPE), kind}, {std::string(detail::X_LINE), line.line}};
}

// Adds the entry's raw line and position to an element's attributes.
Attrs marked(Attrs attrs, const Line& entry) {
    attrs.insert_or_assign(std::string(detail::X_ENTRY), entry.raw);
    attrs.insert_or_assign(std::string(detail::X_LINE), entry.line);
    return attrs;
}

bool flag(const json::Object& map, std::string_view key) {
    const json::Value* v = get(map, key);
    return v && v->as_bool() && *v->as_bool();
}

struct OpenTurn {
    NodeId node;
    std::int64_t last_ts; // of the last entry placed in the turn: its `ended`
    TurnStatus status; // from the last assistant `stopReason`
    std::unordered_map<std::string, NodeId> calls; // by tool call id
};

class Importer {
  public:
    Importer(PatchSink& sink, NodeId session) : sink_(sink), session_(session) {}

    Result<NodeId> insert(NodeId parent, ElementKind kind, Attrs attrs, std::string text, std::int64_t ts) {
        LOA_COMMIT(patch, sink_.commit_at(Draft::insert(parent, kind, std::move(attrs), std::move(text)), ts));
        return patch->node;
    }

    Result<> set(NodeId node, std::string_view name, Value value, std::int64_t ts) {
        LOA_COMMIT(patch, sink_.commit_at(Draft::set(node, std::string(name), std::move(value)), ts));
        return {};
    }

    // Maps one entry of the active path.
    Result<> entry(const Line& entry) {
        const json::Object& json = entry.json;
        const std::string_view type = str_field(json, "type").value_or("");
        if (type == "message") return message(entry);
        if (type == "compaction") return compaction(entry);
        std::optional<std::pair<std::string_view, Value>> update;
        if (type == "model_change") {
            const auto role = str_field(json, "role");
            if (auto model = str_field(json, "model"); model && (!role || *role == "default")) update.emplace(attr::MODEL, *model);
        } else if (type == "thinking_level_change") {
            if (auto level = str_field(json, "thinkingLevel")) update.emplace(attr::EFFORT, *level);
        } else if (type == "mode_change") {
            update.emplace(attr::MODE, str_field(json, "mode") == "plan" ? SessionMode::Plan : SessionMode::Normal);
        } else if (type == "title_change") {
            if (auto title = str_field(json, "title")) update.emplace(attr::TITLE, *title);
        }
        if (update) LOA_CHECK(set(session_, update->first, std::move(update->second), entry.ts));
        return ext(entry, type);
    }

    // Keeps an entry as `<ext type>` under the open turn, or the session.
    Result<> ext(const Line& entry, std::string_view kind) {
        if (turn_) turn_->last_ts = entry.ts;
        LOA_CHECK(insert(turn_ ? turn_->node : session_, ElementKind::Ext, ext_attrs(kind, entry), entry.raw, entry.ts));
        return {};
    }

    Result<> close_turn() {
        if (!turn_) return {};
        OpenTurn open = std::move(*turn_);
        turn_.reset();
        LOA_CHECK(set(open.node, attr::STATUS, open.status, open.last_ts));
        return set(open.node, attr::ENDED, open.last_ts, open.last_ts);
    }

  private:
    Result<> message(const Line& entry) {
        const json::Value* raw = get(entry.json, "message");
        const json::Object* message = raw ? raw->as_object() : nullptr;
        if (!message) return ext(entry, "message");
        const std::string_view role = str_field(*message, "role").value_or("");
        if (role == "user" && !flag(*message, "synthetic") && str_field(*message, "attribution") != "agent") return user(entry, *message);
        if (role == "assistant") return assistant(entry, *message);
        if (role == "toolResult") return tool_result(entry, *message);
        return ext(entry, std::format("message:{}", role));
    }

    Result<> user(const Line& entry, const json::Object& message) {
        LOA_CHECK(close_turn());
        const auto id = str_field(entry.json, "id");
        Attrs turn_attrs{{std::string(attr::STATUS), TurnStatus::Running}, {std::string(attr::STARTED), entry.ts}};
        Attrs attrs{{std::string(attr::ROLE), Role::User}, {std::string(attr::STATUS), MessageStatus::Done}};
        if (id) {
            turn_attrs.emplace(attr::ID, *id);
            attrs.emplace(attr::ID, *id);
        }
        LOA_BIND(turn, start_turn(std::move(turn_attrs), entry.ts));
        LOA_CHECK(insert(*turn, ElementKind::Message, marked(std::move(attrs), entry), content_text(get(message, "content")), entry.ts));
        return {};
    }

    Result<> assistant(const Line& entry, const json::Object& message) {
        const std::int64_t ts = entry.ts;
        NodeId turn;
        if (turn_) turn = turn_->node;
        else {
            LOA_BIND(started, start_turn({{std::string(attr::STATUS), TurnStatus::Running}, {std::string(attr::STARTED), ts}}, ts));
            turn = *started;
        }
        std::optional<std::string> model;
        const auto provider = str_field(message, "provider"), model_name = str_field(message, "model");
        if (provider && model_name) model = std::format("{}/{}", *provider, *model_name);
        else if (model_name || provider) model = std::string(model_name ? *model_name : *provider);

        bool marked_once = false;
        auto mark_first = [&](Attrs attrs) { return std::exchange(marked_once, true) ? attrs : marked(std::move(attrs), entry); };
        std::optional<NodeId> last_message;
        const json::Value* content = get(message, "content");
        const json::Array* blocks = content ? content->as_array() : nullptr;
        static const json::Array none;
        for (const json::Value& value : blocks ? *blocks : none) {
            const json::Object* block = value.as_object();
            if (!block) continue;
            const auto kind = str_field(*block, "type");
            if (kind == "text" || kind == "thinking") {
                const bool thinking = kind == "thinking";
                Attrs attrs{{std::string(attr::ROLE), Role::Assistant}, {std::string(attr::STATUS), MessageStatus::Done}};
                if (thinking) attrs.emplace(attr::KIND, MessageKind::Thinking);
                if (model) attrs.emplace(attr::MODEL, *model);
                LOA_BIND(node, insert(turn, ElementKind::Message, mark_first(std::move(attrs)), string_field(*block, thinking ? "thinking" : "text"), ts));
                last_message = *node;
            } else if (kind == "toolCall") {
                const auto call_id = str_field(*block, "id");
                Attrs attrs{{std::string(attr::TOOL), string_field(*block, "name")}, {std::string(attr::STATUS), CallStatus::Running},
                            {std::string(attr::STARTED), ts}};
                if (call_id) attrs.emplace(attr::CALL_ID, *call_id);
                if (auto intent = str_field(*block, "intent")) attrs.emplace(attr::TITLE, *intent);
                LOA_BIND(call, insert(turn, ElementKind::Call, mark_first(std::move(attrs)), "", ts));
                const json::Value* arguments = get(*block, "arguments");
                LOA_CHECK(insert(*call, ElementKind::Input, {{std::string(attr::FORMAT), "json"}}, arguments ? detail::to_line(*arguments) : "{}", ts));
                if (call_id && turn_) turn_->calls.insert_or_assign(std::string(*call_id), *call);
            }
        }
        if (!marked_once) LOA_CHECK(ext(entry, "message"));
        const json::Value* usage_value = get(message, "usage");
        if (const json::Object* usage = usage_value ? usage_value->as_object() : nullptr) {
            Attrs attrs;
            for (auto [name, key] : {std::pair{attr::INPUT_TOKENS, "input"}, std::pair{attr::OUTPUT_TOKENS, "output"},
                                     std::pair{attr::CACHE_READ_TOKENS, "cacheRead"}, std::pair{attr::CACHE_WRITE_TOKENS, "cacheWrite"}}) {
                const json::Value* count = get(*usage, key);
                if (auto n = count ? count->as_i64() : std::nullopt) attrs.emplace(name, *n);
            }
            if (const json::Value* cost = get(*usage, "cost"))
                if (const json::Value* total = cost->find("total"))
                    if (auto value = total->as_f64()) attrs.emplace(attr::COST, *value);
            if (model) attrs.emplace(attr::MODEL, *model);
            LOA_CHECK(insert(last_message.value_or(turn), ElementKind::Usage, std::move(attrs), "", ts));
        }
        if (turn_) {
            turn_->last_ts = ts;
            const auto stop = str_field(message, "stopReason");
            turn_->status = stop == "error" ? TurnStatus::Error : stop == "aborted" ? TurnStatus::Cancelled : TurnStatus::Done;
        }
        return {};
    }

    Result<> tool_result(const Line& entry, const json::Object& message) {
        std::optional<NodeId> call;
        if (auto id = str_field(message, "toolCallId"); id && turn_)
            if (auto it = turn_->calls.find(std::string(*id)); it != turn_->calls.end()) call = it->second;
        if (!call) return ext(entry, "message");
        const std::int64_t ts = entry.ts;
        const bool is_error = flag(message, "isError");
        LOA_CHECK(insert(*call, ElementKind::Result, marked({{std::string(attr::IS_ERROR), is_error}}, entry),
                         content_text(get(message, "content")), ts));
        LOA_CHECK(set(*call, attr::STATUS, is_error ? CallStatus::Error : CallStatus::Done, ts));
        LOA_CHECK(set(*call, attr::ENDED, ts, ts));
        if (turn_) turn_->last_ts = ts;
        return {};
    }

    Result<> compaction(const Line& entry) {
        Value::List covers(turns_.begin(), turns_.end());
        Attrs attrs{{std::string(attr::COVERS), std::move(covers)}, {std::string(attr::CREATED), entry.ts}};
        const json::Value* tokens_value = get(entry.json, "tokensBefore");
        if (auto tokens = tokens_value ? tokens_value->as_i64() : std::nullopt) attrs.emplace(attr::TOKENS_BEFORE, *tokens);
        LOA_CHECK(insert(session_, ElementKind::Compaction, marked(std::move(attrs), entry), string_field(entry.json, "summary"), entry.ts));
        return {};
    }

    Result<NodeId> start_turn(Attrs attrs, std::int64_t ts) {
        LOA_BIND(turn, insert(session_, ElementKind::Turn, std::move(attrs), "", ts));
        turns_.push_back(*turn);
        turn_ = OpenTurn{*turn, ts, TurnStatus::Done, {}};
        return *turn;
    }

    PatchSink& sink_;
    NodeId session_;
    std::optional<OpenTurn> turn_;
    std::vector<NodeId> turns_; // every `<turn>` inserted so far
};

} // namespace

std::string content_text(const json::Value* content) {
    if (!content) return {};
    if (const std::string* text = content->as_string()) return *text;
    const json::Array* blocks = content->as_array();
    if (!blocks) return {};
    std::string out;
    bool first = true;
    for (const json::Value& block : *blocks) {
        const json::Value* type = block.find("type");
        const json::Value* text = block.find("text");
        if (!type || !type->as_string() || *type->as_string() != "text" || !text || !text->as_string()) continue;
        if (!std::exchange(first, false)) out += '\n';
        out += *text->as_string();
    }
    return out;
}

Result<> import_str(std::string_view text, PatchSink& sink, std::string_view node) {
    std::vector<Line> lines = parse_lines(text);
    std::size_t next = !lines.empty() && str_field(lines[0].json, "type") == "title" ? 1 : 0;
    if (next >= lines.size()) return std::unexpected(::loa::Error(::loa::Errc::parse, std::string("malformed native session: ") + ("the file has no session header")));
    std::optional<Line> title_slot;
    if (next) title_slot = std::move(lines[0]);
    Line header = std::move(lines[next++]);
    if (str_field(header.json, "type") != "session" || !str_field(header.json, "id"))
        return std::unexpected(::loa::Error(::loa::Errc::parse, std::string("malformed native session: ") + (std::format("line {} isn't a session header", header.line))));
    std::vector<Line> entries(std::make_move_iterator(lines.begin() + static_cast<std::ptrdiff_t>(next)), std::make_move_iterator(lines.end()));

    migrate(header, entries);
    const auto timestamp = [](const Line& line) -> std::optional<std::int64_t> {
        auto stamp = str_field(line.json, "timestamp");
        return stamp ? loa::runtime::time::parse_iso_ms(*stamp) : std::nullopt;
    };
    if (header.changed) header.raw = to_line(header.json);
    header.ts = timestamp(header).value_or(0);
    std::int64_t previous = header.ts;
    for (Line& entry : entries) {
        if (entry.changed) entry.raw = to_line(entry.json);
        previous = entry.ts = timestamp(entry).value_or(previous);
    }

    std::optional<std::string_view> title;
    if (title_slot) title = str_field(title_slot->json, "title");
    if (!title) title = str_field(header.json, "title");
    const std::string_view id = str_field(header.json, "id").value_or("");
    Attrs attrs{{std::string(attr::ID), id}, {std::string(attr::HARNESS), HARNESS}, {std::string(attr::NODE), node},
                {std::string(attr::CREATED), header.ts}, {std::string(attr::SCHEMA), static_cast<std::int64_t>(SCHEMA_VERSION)},
                {std::string(attr::NATIVE_ID), id}, {std::string(X_ENTRY), header.raw}, {std::string(X_LINE), header.line}};
    if (auto cwd = str_field(header.json, "cwd")) attrs.emplace(attr::CWD, *cwd);
    if (title) attrs.emplace(attr::TITLE, *title);
    LOA_COMMIT(root, sink.commit_at(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, std::move(attrs), ""), header.ts));
    const NodeId session = root->node;

    Importer importer(sink, session);
    if (title_slot) LOA_CHECK(importer.insert(session, ElementKind::Ext, ext_attrs("title", *title_slot), title_slot->raw, header.ts));
    std::vector<bool> on_path(entries.size(), false);
    for (std::size_t index : active_path(entries)) {
        on_path[index] = true;
        LOA_CHECK(importer.entry(entries[index]));
    }
    LOA_CHECK(importer.close_turn());
    for (std::size_t index = 0; index < entries.size(); ++index)
        if (!on_path[index]) LOA_CHECK(importer.insert(session, ElementKind::Ext, ext_attrs("branch", entries[index]), entries[index].raw, entries[index].ts));
    return {};
}

} // namespace loa::harness::omp::native
