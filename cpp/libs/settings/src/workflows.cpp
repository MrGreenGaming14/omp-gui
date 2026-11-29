// Workflows: a `modelRoles` entry of config.yml plus its RULES.md section. Edits leave every
// byte outside the edited section alone and refuse when either file changed since loading.

#include <algorithm>

#include "loa/settings/models.hpp"

namespace loa::settings::omp {
namespace {

constexpr std::string_view START = "<!-- omp-gui:workflow ";
constexpr std::string_view START_PREFIX = "<!-- omp-gui:workflow";
constexpr std::string_view END = "<!-- /omp-gui:workflow -->";
constexpr std::string_view END_PREFIX = "<!-- /omp-gui:workflow";
constexpr std::string_view WHEN = "When the active model role is `";
constexpr std::string_view ALLOWED = "- Allowed agents: ";
constexpr std::string_view DISALLOWED = "- Disallowed agents: ";
constexpr std::string_view FIELD = "<!-- loa:workflow-field -->";
constexpr std::string_view NOTES = "<!-- loa:workflow-notes -->";

std::unexpected<Error> invalid(std::string field, std::string reason) { return fail(Errc::invalid_argument, field + ": " + reason); }
std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}
std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    for (std::size_t at = 0; (at = s.find(from, at)) != s.npos; at += to.size()) s.replace(at, from.size(), to);
    return s;
}
std::string lf(std::string_view s) { return replace_all(std::string(s), "\r\n", "\n"); }
bool iequal(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}
std::vector<std::string_view> lines_of(std::string_view s) {
    std::vector<std::string_view> out;
    for (std::size_t pos = 0; pos < s.size();) {
        auto nl = s.find('\n', pos);
        auto line = s.substr(pos, nl == s.npos ? s.npos : nl - pos);
        if (line.ends_with('\r')) line.remove_suffix(1);
        out.push_back(line);
        pos = nl == s.npos ? s.size() : nl + 1;
    }
    return out;
}
std::string join(std::span<const std::string_view> lines) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) out += (i ? "\n" : "") + std::string(lines[i]);
    return out;
}
bool marker(std::string_view s) {
    return std::ranges::any_of(lines_of(s), [](auto l) {
        l = trim(l);
        return l.starts_with(START_PREFIX) || l.starts_with(END_PREFIX);
    });
}
bool plain_text(std::string_view s) {
    return !marker(s) && std::ranges::none_of(lines_of(s), [](auto l) { return l == FIELD || l == NOTES; });
}
std::vector<std::string> backticked(std::string_view line) {
    line = line.substr(0, line.find(". "));
    std::vector<std::string> out;
    for (std::size_t a = line.find('`'); a != line.npos;) {
        auto b = line.find('`', a + 1);
        if (b == line.npos) break;
        out.emplace_back(line.substr(a + 1, b - a - 1));
        a = line.find('`', b + 1);
    }
    return out;
}

struct Block {
    std::string role;
    std::size_t start, end; // byte span in the file
    Rules rules;
};
struct Parsed {
    std::vector<Block> blocks;
    bool crlf = false;
};

Result<std::string> render(std::string_view role, const Rules& r, bool crlf);

// The field sections after the agent lists of a managed body, or none when they don't read back.
bool read_fields(std::span<const std::string_view> lines, Rules& r) {
    std::size_t i = std::ranges::find_if(lines, [](auto l) { return l == FIELD || l == NOTES; }) - lines.begin();
    r.notes = std::string(trim(join(lines.first(i))));
    while (i < lines.size()) {
        if (lines[i] == NOTES) {
            if (!r.notes.empty() || i + 2 >= lines.size() || lines[i + 1] != "### Notes" || !lines[i + 2].empty()) return false;
            r.notes = join(lines.subspan(i + 3));
            return true;
        }
        std::size_t end = std::find_if(lines.begin() + i + 1, lines.end(), [](auto l) { return l == FIELD || l == NOTES; }) - lines.begin();
        auto section = lines.subspan(i + 1, end - i - 1);
        if (section.size() < 2 || !section[0].starts_with("### ") || !section[1].empty()) return false;
        auto body = section.subspan(2);
        if (end < lines.size() && !body.empty() && body.back().empty()) body = body.first(body.size() - 1);
        const std::string head(section[0].substr(4)), text = join(body);
        if (head == "When to use" && r.description.empty()) r.description = text;
        else if (head == "Routing" && r.routing.empty()) {
            for (auto l : lines_of(text)) {
                auto sep = l.find("`: ");
                if (!l.starts_with("- `") || sep == l.npos) return false;
                r.routing.push_back({std::string(l.substr(3, sep - 3)), std::string(l.substr(sep + 3))});
            }
        } else if (head == "Steps" && r.steps.empty()) {
            for (auto l : lines_of(text)) {
                auto prefix = std::to_string(r.steps.size() + 1) + ". ";
                if (!l.starts_with(prefix)) return false;
                r.steps.emplace_back(l.substr(prefix.size()));
            }
        } else if (head == "When to use" || head == "Routing" || head == "Steps") return false;
        else r.blocks.push_back({head, text});
        i = end;
    }
    return true;
}

// A marked section between lines `i` and `close` (exclusive bodies), managed when it renders back identically.
Block marked(std::string_view text, const std::vector<std::pair<std::size_t, std::string_view>>& lines, std::size_t i, std::size_t close,
             std::string role) {
    std::vector<std::string_view> body;
    for (std::size_t k = i + 1; k < close; ++k) body.push_back(lines[k].second);
    Block b{std::move(role), lines[i].first, lines[close].first + lines[close].second.size(), {}};
    auto when = std::ranges::find_if(body, [](auto l) { return l.starts_with(WHEN); });
    if (when != body.end()) {
        Rules r{.kind = Rules::Kind::Managed, .name = b.role};
        if (auto h = std::ranges::find_if(body, [](auto l) { return l.starts_with("## "); }); h != body.end() && trim(h->substr(3)).ends_with(" Mode"))
            r.name = std::string(trim(trim(h->substr(3)).substr(0, trim(h->substr(3)).size() - 5)));
        std::size_t n = (when - body.begin()) + 1;
        if (n < body.size() && body[n].empty()) ++n;
        for (; n < body.size(); ++n) {
            if (body[n].starts_with(ALLOWED)) r.allowed = backticked(body[n]);
            else if (body[n].starts_with(DISALLOWED)) r.disallowed = backticked(body[n]);
            else break;
        }
        auto rendered = read_fields(std::span(body).subspan(n), r) ? render(b.role, r, false) : fail(Errc::parse, "");
        if (rendered && *rendered == lf(text.substr(b.start, b.end - b.start))) return b.rules = std::move(r), b;
    }
    const std::size_t from = lines[i + 1 < lines.size() ? i + 1 : i].first;
    b.rules = {.kind = Rules::Kind::External, .text = std::string(text.substr(from, lines[close].first - from))};
    return b;
}

Result<Parsed> parse(std::string_view text) {
    Parsed p;
    p.crlf = text.substr(0, text.find('\n')).ends_with('\r') && text.find('\n') != text.npos;
    std::vector<std::pair<std::size_t, std::string_view>> lines; // offset, text without line break
    for (std::size_t pos = 0; pos < text.size();) {
        auto nl = text.find('\n', pos);
        auto end = nl == text.npos ? text.size() : nl + 1;
        auto raw = text.substr(pos, end - pos);
        while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r')) raw.remove_suffix(1);
        lines.emplace_back(pos, raw);
        pos = end;
    }
    auto heading = [](std::string_view l) -> std::size_t {
        std::size_t n = l.find_first_not_of('#');
        return n >= 1 && n <= 6 && n < l.size() && l[n] == ' ' ? n : 0;
    };
    for (std::size_t i = 0; i < lines.size();) {
        const auto t = trim(lines[i].second);
        const std::string at = "line " + std::to_string(i + 1);
        if (t.starts_with(END_PREFIX)) return invalid("RULES.md", at + " has an unmatched workflow end marker");
        if (t.starts_with(START_PREFIX)) {
            auto role = t.starts_with(START) && t.ends_with("-->") ? trim(t.substr(START.size(), t.size() - START.size() - 3)) : "";
            if (role.empty() || role.find_first_of(" \t") != role.npos) return invalid("RULES.md", at + " has a malformed workflow start marker");
            std::size_t close = i + 1;
            for (; close < lines.size(); ++close) {
                auto c = trim(lines[close].second);
                if (c.starts_with(START_PREFIX)) return invalid("RULES.md", "nested workflow start marker");
                if (c.starts_with(END_PREFIX)) {
                    if (c != END) return invalid("RULES.md", "malformed workflow end marker");
                    break;
                }
            }
            if (close == lines.size()) return invalid("RULES.md", "workflow start marker has no end marker");
            for (std::size_t k = i + 1; k < close; ++k)
                if (lines[k].second.starts_with(WHEN)) {
                    if (lines[k].second.substr(WHEN.size()).substr(0, lines[k].second.substr(WHEN.size()).find('`')) != role)
                        return invalid("RULES.md", "workflow marker `" + std::string(role) + "` does not match its role line");
                    break;
                }
            p.blocks.push_back(marked(text, lines, i, close, std::string(role)));
            i = close + 1;
            continue;
        }
        if (std::size_t level = heading(lines[i].second); level && trim(lines[i].second).ends_with(" Mode")) {
            std::size_t end = i + 1;
            for (; end < lines.size(); ++end) {
                auto l = trim(lines[end].second);
                if (l.starts_with(START_PREFIX) || l.starts_with(END_PREFIX) || (heading(lines[end].second) && heading(lines[end].second) <= level)) break;
            }
            for (std::size_t k = i + 1; k < end; ++k) {
                auto w = lines[k].second.find(WHEN);
                if (w == std::string_view::npos) continue;
                auto rest = lines[k].second.substr(w + WHEN.size());
                if (rest.find('`') == rest.npos) continue;
                const std::size_t finish = end < lines.size() ? lines[end].first : text.size();
                p.blocks.push_back({std::string(rest.substr(0, rest.find('`'))), lines[i].first, finish,
                                    {.kind = Rules::Kind::HandWritten, .text = std::string(text.substr(lines[i].first, finish - lines[i].first))}});
                break;
            }
            i = end;
            continue;
        }
        ++i;
    }
    for (std::size_t k = 0; k < p.blocks.size(); ++k)
        for (std::size_t j = 0; j < k; ++j)
            if (iequal(p.blocks[j].role, p.blocks[k].role)) return invalid("RULES.md", "the role `" + p.blocks[k].role + "` is defined more than once");
    return p;
}

Result<std::string> render(std::string_view role, const Rules& r, bool crlf) {
    if (r.kind == Rules::Kind::None) return std::string();
    if (r.kind == Rules::Kind::External) return invalid("rules", "external rules must retain their existing markers");
    if (r.kind == Rules::Kind::HandWritten) {
        if (r.text.find("omp-gui:workflow") != std::string::npos) return invalid("rules", "hand-written rules must not contain workflow markers");
        return crlf ? replace_all(lf(r.text), "\n", "\r\n") : lf(r.text);
    }
    auto line_ok = [](const std::string& s) { return !s.empty() && s.find_first_of("\n\r") == s.npos; };
    if (trim(r.name).empty() || trim(r.name) != r.name || r.name.find_first_of("\n\r`") != std::string::npos)
        return invalid("workflow name", "must be one line without backticks");
    auto bad_agent = [](const std::string& a) { return trim(a).empty() || a.find_first_of("\n\r`") != a.npos; };
    if (std::ranges::any_of(r.allowed, bad_agent) || std::ranges::any_of(r.disallowed, bad_agent)) return invalid("agents", "invalid agent name");
    bool bad = marker(r.notes) || !plain_text(r.description) || std::ranges::any_of(r.blocks, [](const auto& b) { return !plain_text(b.text); }) ||
               std::ranges::any_of(r.steps, [&](const auto& s) { return !line_ok(s) || !plain_text(s); });
    for (std::size_t i = 0; !bad && i < r.routing.size(); ++i) {
        const auto& n = r.routing[i];
        bad = std::ranges::find(r.allowed, n.agent) == r.allowed.end() || !line_ok(n.note) || !plain_text(n.note) ||
              std::any_of(r.routing.begin(), r.routing.begin() + static_cast<std::ptrdiff_t>(i), [&](const auto& o) { return o.agent == n.agent; });
    }
    bad = bad || std::ranges::any_of(r.blocks, [&](const auto& b) {
              return !line_ok(b.heading) || trim(b.heading) != b.heading || b.heading == "When to use" || b.heading == "Routing" || b.heading == "Steps";
          });
    if (bad) return invalid("workflow fields", "invalid field text, routing agent, or block heading");
    std::string out = std::string(START) + std::string(role) + " -->\n## " + r.name + " Mode\n\n" + std::string(WHEN) + std::string(role) +
                      "`, operate in " + r.name + " Mode.\n";
    for (auto [label, rule, agents] : {std::tuple{ALLOWED, "Route work only to these agents.", &r.allowed},
                                       std::tuple{DISALLOWED, "Never route work to these agents.", &r.disallowed}}) {
        if (agents->empty()) continue;
        if (out.ends_with("Mode.\n")) out += '\n';
        out += label;
        for (std::size_t k = 0; k < agents->size(); ++k) out += (k ? ", `" : "`") + (*agents)[k] + "`";
        out += ". " + std::string(rule) + "\n";
    }
    const std::string notes_lf = lf(r.notes);
    std::string_view notes = notes_lf;
    while (notes.starts_with('\n')) notes.remove_prefix(1);
    while (notes.ends_with('\n')) notes.remove_suffix(1);
    const bool marked_notes = !plain_text(notes) || notes.starts_with(ALLOWED) || notes.starts_with(DISALLOWED);
    if (!notes.empty() && !marked_notes) out += "\n" + std::string(notes) + "\n";
    auto section = [&](std::string_view head, const std::string& content) { out += "\n" + std::string(FIELD) + "\n### " + std::string(head) + "\n\n" + content + "\n"; };
    if (!r.description.empty()) section("When to use", lf(r.description));
    std::string list;
    for (const auto& n : r.routing) list += (list.empty() ? "" : "\n") + ("- `" + n.agent + "`: " + n.note);
    if (!list.empty()) section("Routing", list);
    list.clear();
    for (std::size_t k = 0; k < r.steps.size(); ++k) list += (k ? "\n" : "") + std::to_string(k + 1) + ". " + r.steps[k];
    if (!list.empty()) section("Steps", list);
    for (const auto& b : r.blocks) section(b.heading, lf(b.text));
    if (marked_notes) out += "\n" + std::string(NOTES) + "\n### Notes\n\n" + std::string(notes) + "\n";
    out += END;
    return crlf ? replace_all(out, "\n", "\r\n") : out;
}

Result<> unchanged(const std::filesystem::path& path, const std::optional<std::string>& seen) {
    auto now = runtime::fs::read_optional(path);
    if (!now) return fail(Errc::io, path.string() + ": " + now.error().msg);
    if (*now != seen) return fail(Errc::conflict, path.string() + " changed on disk since it was loaded");
    return {};
}
Result<> unchanged(const OmpFiles& f, const WorkflowSnapshot& s) {
    auto ok = unchanged(f.config(), s.config);
    return ok ? unchanged(f.rules(), s.rules) : ok;
}

// Writes config.yml (after omp validated it) and then RULES.md; restores config.yml when the
// RULES.md write fails and nobody changed config.yml in between.
Result<> commit(const OmpFiles& files, OmpConfig& config, const WorkflowSnapshot& snap, const std::string& rules, const Validator& validator) {
    const bool edited = config.is_edited();
    if (edited) {
        if (auto ok = config.validate(validator); !ok) return ok;
        if (auto ok = unchanged(files, snap); !ok) return ok;
        if (auto ok = config.save(); !ok) return ok;
    }
    if (rules == snap.rules.value_or("")) return {};
    auto written = runtime::fs::write_atomic(files.rules(), rules);
    if (written) return {};
    const std::string why = "writing RULES.md failed (" + written.error().msg + ")";
    if (!edited) return fail(Errc::io, why);
    if (runtime::fs::read_optional(files.config()).value_or(std::nullopt) != config.text())
        return fail(Errc::io, why + "; config.yml changed afterwards and was not restored");
    std::error_code ec;
    auto restored = snap.config ? runtime::fs::write_atomic(files.config(), *snap.config).transform([] { return true; })
                                : Result<bool>(std::filesystem::remove(files.config(), ec));
    if (!restored || ec) return fail(Errc::io, why + "; restoring config.yml failed");
    return fail(Errc::io, why);
}

struct Loaded {
    Parsed parsed;
    OmpConfig config;
};
Result<Loaded> load_both(const OmpFiles& files, const WorkflowSnapshot& snap) {
    if (auto ok = unchanged(files, snap); !ok) return std::unexpected(ok.error());
    auto parsed = parse(snap.rules.value_or(""));
    if (!parsed) return std::unexpected(parsed.error());
    auto config = OmpConfig::load(files.config());
    if (!config) return std::unexpected(config.error());
    return Loaded{std::move(*parsed), std::move(*config)};
}

// The new section text for `w`, replacing `existing` (or appended).
Result<std::string> replacement(const std::string& text, const Workflow& w, const Block* existing, bool same_role, bool crlf) {
    if (w.rules.kind == Rules::Kind::External) {
        if (!existing) return invalid("rules", "external rules must retain their existing marker");
        if (!same_role) return invalid("role", "an externally edited workflow cannot be renamed");
        const std::string original = text.substr(existing->start, existing->end - existing->start);
        if (existing->rules == w.rules) return original;
        if (marker(w.rules.text)) return invalid("rules", "the raw text must not contain workflow markers");
        const auto first = original.find('\n'), last = original.rfind('\n');
        if (first == std::string::npos) return invalid("RULES.md", "workflow marker has no body");
        const std::string_view eol = original.substr(0, first + 1).ends_with("\r\n") ? "\r\n" : "\n";
        const std::string& body = w.rules.text;
        return original.substr(0, first + 1) + body + (body.empty() || body.ends_with('\n') ? "" : std::string(eol)) + original.substr(last + 1);
    }
    if (existing && w.rules.kind == Rules::Kind::Managed && same_role && existing->rules == w.rules)
        return text.substr(existing->start, existing->end - existing->start);
    return render(w.role, w.rules, crlf);
}

} // namespace

Result<std::string> role_for(std::string_view name) {
    std::string role;
    bool gap = false;
    for (char c : trim(name)) {
        const bool keep = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
        if (keep && gap && !role.empty()) role += '_';
        gap = !keep;
        if (keep) role += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    while (role.starts_with('_')) role.erase(0, 1);
    while (role.ends_with('_')) role.pop_back();
    if (!validate_role_name(role)) return invalid("workflow name", "must contain letters or digits");
    return role;
}

Result<std::pair<std::vector<Workflow>, WorkflowSnapshot>> load_workflows(const OmpFiles& files) {
    WorkflowSnapshot snap;
    for (auto [path, out] : {std::pair{files.rules(), &snap.rules}, std::pair{files.config(), &snap.config}}) {
        auto text = runtime::fs::read_optional(path);
        if (!text) return fail(Errc::io, path.string() + ": " + text.error().msg);
        *out = std::move(*text);
    }
    auto loaded = load_both(files, snap);
    if (!loaded) return std::unexpected(loaded.error());
    auto roles = loaded->config.model_roles();
    if (!roles) return std::unexpected(roles.error());
    std::vector<Workflow> out;
    for (auto& r : *roles) {
        auto b = std::ranges::find(loaded->parsed.blocks, r.role, &Block::role);
        out.push_back({std::move(r.role), std::move(r.candidates), b == loaded->parsed.blocks.end() ? Rules{} : b->rules});
    }
    return std::pair{std::move(out), std::move(snap)};
}

Result<> save_workflow(const OmpFiles& files, const Workflow& w, std::optional<std::string_view> previous, const WorkflowSnapshot& snap,
                       const Validator& validator) {
    if (auto ok = validate_role_name(w.role); !ok) return ok;
    if (iequal(w.role, "default")) return invalid("role", "`default` is reserved");
    auto loaded = load_both(files, snap);
    if (!loaded) return std::unexpected(loaded.error());
    auto& [parsed, config] = *loaded;
    const std::string text = snap.rules.value_or("");
    std::optional<RoleAssignment> old;
    if (previous) {
        auto found = config.model_role(*previous);
        if (!found) return std::unexpected(found.error());
        if (!*found) return invalid("role", "workflow role no longer exists");
        old = std::move(*found);
    }
    const bool same_role = previous && *previous == w.role;
    auto other = [&](std::string_view role) { return !(previous && role == *previous) && iequal(role, w.role); };
    auto roles = config.model_roles();
    if (!roles) return std::unexpected(roles.error());
    if (!same_role && (std::ranges::any_of(*roles, [&](const auto& r) { return other(r.role); }) ||
                       std::ranges::any_of(parsed.blocks, [&](const auto& b) { return other(b.role); })))
        return invalid("role", "role already exists (case insensitive)");
    const Block* existing = nullptr;
    if (previous)
        if (auto b = std::ranges::find(parsed.blocks, *previous, &Block::role); b != parsed.blocks.end()) existing = &*b;
    if (existing && existing->rules.kind != w.rules.kind) return invalid("rules", "cannot convert between managed and hand-written sections");
    auto section = replacement(text, w, existing, same_role, parsed.crlf);
    if (!section) return std::unexpected(section.error());
    const std::string eol = parsed.crlf ? "\r\n" : "\n";
    if (w.rules.kind == Rules::Kind::HandWritten) {
        if (previous && !same_role) *section = replace_all(*section, "`" + std::string(*previous) + "`", "`" + w.role + "`");
        if (!section->ends_with('\n') && (!existing || existing->end < text.size())) *section += eol; // text that follows starts on its own line
        auto checked = parse(*section);
        if (!checked || checked->blocks.size() != 1 || checked->blocks[0].role != w.role || checked->blocks[0].start != 0 ||
            checked->blocks[0].end != section->size())
            return invalid("rules", "hand-written text must remain one mode section naming its role");
    }
    std::string rules = text;
    std::size_t start = text.size();
    if (existing) {
        start = existing->start;
        rules = text.substr(0, existing->start) + *section + text.substr(existing->end);
    } else if (!section->empty()) {
        if (!rules.empty()) rules += (rules.ends_with('\n') ? "" : eol) + eol;
        start = rules.size();
        rules += *section + (section->ends_with('\n') ? "" : eol);
    }
    // Every other section must read as before, and the edited one must span exactly the new text.
    auto after = parse(rules);
    if (!after) return std::unexpected(after.error());
    std::vector<std::pair<std::string, std::string_view>> before_rest, after_rest;
    for (const auto& b : parsed.blocks)
        if (!previous || b.role != *previous) before_rest.emplace_back(b.role, trim(std::string_view(text).substr(b.start, b.end - b.start)));
    const Block* mine = nullptr;
    for (const auto& b : after->blocks) {
        if (b.role != w.role) after_rest.emplace_back(b.role, trim(std::string_view(rules).substr(b.start, b.end - b.start)));
        else if (!mine) mine = &b;
    }
    if (w.rules.kind == Rules::Kind::Managed && (!mine || mine->rules.kind != Rules::Kind::Managed))
        return invalid("workflow fields", "these fields cannot be read back as structured rules");
    const auto span = mine ? std::pair{mine->start, mine->end} : std::pair{start, start};
    if (before_rest != after_rest || span != std::pair{start, start + section->size()})
        return invalid("rules", "the edit would change other sections of RULES.md: keep the section's heading level");
    std::vector<Selector> models = w.models;
    if (!previous && models.empty()) {
        auto def = config.model_role("default");
        if (!def || !*def) return invalid("modelRoles", "there is no default role to copy");
        models = (*def)->candidates;
    }
    if (!same_role || (old && old->candidates != models)) {
        if (auto ok = config.set_model_role(w.role, models); !ok) return ok;
        if (previous && !same_role)
            if (auto ok = config.clear_model_role(*previous); !ok) return std::unexpected(ok.error());
    }
    return commit(files, config, snap, rules, validator);
}

Result<> remove_workflow(const OmpFiles& files, std::string_view role, const WorkflowSnapshot& snap, const Validator& validator) {
    if (iequal(role, "default")) return invalid("role", "`default` is reserved");
    auto loaded = load_both(files, snap);
    if (!loaded) return std::unexpected(loaded.error());
    auto& [parsed, config] = *loaded;
    auto found = config.model_role(role);
    if (!found) return std::unexpected(found.error());
    if (!*found) return invalid("role", "workflow role does not exist");
    if (auto ok = config.clear_model_role(role); !ok) return std::unexpected(ok.error());
    const std::string text = snap.rules.value_or("");
    std::string rules = text;
    if (auto b = std::ranges::find(parsed.blocks, role, &Block::role); b != parsed.blocks.end()) {
        std::size_t start = b->start, end = b->end;
        if (b->rules.kind == Rules::Kind::Managed) { // take the section's line break and one blank line before it
            end += text.compare(end, 2, "\r\n") == 0 ? 2 : text.compare(end, 1, "\n") == 0 ? 1 : 0;
            const std::string_view before = std::string_view(text).substr(0, start);
            const std::size_t len = before.ends_with("\r\n") ? 2 : before.ends_with('\n') ? 1 : 0;
            if (len && before.substr(0, before.size() - len).ends_with('\n')) start -= len;
        }
        rules = text.substr(0, start) + text.substr(end);
    }
    return commit(files, config, snap, rules, validator);
}

} // namespace loa::settings::omp
