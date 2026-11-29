#include <algorithm>
#include <fstream>
#include <sstream>

#include "loa/session/session.hpp"

namespace loa::session {

namespace fs = std::filesystem;
using core::Draft;
using core::ElementKind;
using core::NodeId;
using core::Value;
namespace attr = core::attr;

namespace {

constexpr std::string_view SPACE = " \t\r\n\v\f";

std::string_view trim(std::string_view s, std::string_view chars = SPACE) {
    const auto b = s.find_first_not_of(chars);
    if (b == std::string_view::npos) return {};
    return s.substr(b, s.find_last_not_of(chars) - b + 1);
}

Result<NodeId> insert(core::PatchSink& sink, NodeId parent, ElementKind kind, core::Attrs attrs, std::string text = {}) {
    auto patch = sink.commit(Draft::insert(parent, kind, std::move(attrs), std::move(text)));
    if (!patch) return std::unexpected(patch.error());
    return patch->node;
}

Result<> set(core::PatchSink& sink, NodeId node, std::string_view name, Value value) {
    auto patch = sink.commit(Draft::set(node, std::string(name), std::move(value)));
    if (!patch) return std::unexpected(patch.error());
    return {};
}

Result<NodeId> add_step(core::PatchSink& sink, NodeId root, std::string text) {
    return insert(sink, root, ElementKind::Todo, {{std::string(attr::STATE), core::TodoState::InProgress}}, std::move(text));
}

} // namespace

// ---------------------------------------------------------------- plan gate

PlanPermit::~PlanPermit() {
    std::scoped_lock lock(gate_->mutex_);
    if (auto it = gate_->sessions_.find(session_); it != gate_->sessions_.end() && it->second.permits > 0)
        --it->second.permits;
}

void PlanGate::enforce_through_approvals(std::string_view session) {
    std::scoped_lock lock(mutex_);
    auto it = sessions_.find(session);
    if (it == sessions_.end()) it = sessions_.emplace(std::string(session), Entry{}).first;
    it->second.enforced = true;
}

bool PlanGate::enforceable(std::string_view session) const {
    std::scoped_lock lock(mutex_);
    auto it = sessions_.find(session);
    return it != sessions_.end() && it->second.enforced;
}

bool PlanGate::active(std::string_view session) const {
    std::scoped_lock lock(mutex_);
    auto it = sessions_.find(session);
    return it != sessions_.end() && it->second.permits > 0;
}

std::optional<contracts::Answer> PlanGate::verdict(std::string_view session, const core::Node& decision) const {
    const bool approval = decision.kind == ElementKind::Decision &&
                          decision.str_attr(attr::KIND) == core::as_str(core::DecisionKind::Approval) &&
                          decision.str_attr(attr::STATUS) == core::as_str(core::DecisionStatus::Waiting);
    if (!approval || !active(session)) return std::nullopt;
    return contracts::Answer{decision.id, {std::string(core::answer::DENY)}, std::string(plan::DENY_REASON), "plan-mode"};
}

Result<PermitPtr> PlanGate::permit(std::string_view session) {
    {
        std::scoped_lock lock(mutex_);
        auto it = sessions_.find(session);
        if (it == sessions_.end() || !it->second.enforced)
            return fail(Errc::unsupported, "this harness can't be limited to read-only tools");
        ++it->second.permits;
    }
    return std::make_unique<PlanPermit>(shared_from_this(), std::string(session));
}

// ---------------------------------------------------------------- plan mode

namespace plan {

std::string wrap_prompt(std::string_view text) { return std::string(text) + "\n\n" + std::string(PLAN_STEP); }

Result<NodeId> begin(const core::Dom& dom, core::PatchSink& sink) {
    const auto* root = dom.root();
    if (!root) return fail(Errc::not_found, "the session has no root");
    if (auto ok = set(sink, root->id, attr::MODE, core::SessionMode::Plan); !ok) return std::unexpected(ok.error());
    return add_step(sink, root->id, "Write and review a plan");
}

Result<NodeId> submit(core::PatchSink& sink, NodeId session, NodeId step, std::string_view plan) {
    if (auto ok = set(sink, step, attr::STATE, core::TodoState::Done); !ok) return std::unexpected(ok.error());
    return insert(sink, session, ElementKind::Decision,
                  {{std::string(attr::KIND), core::DecisionKind::Plan},
                   {std::string(attr::STATUS), core::DecisionStatus::Waiting},
                   {std::string(attr::CREATED), core::now_ms()}},
                  std::string(plan));
}

bool is_app_plan(const core::Dom& dom, NodeId decision) {
    const auto* node = dom.get(decision);
    const auto* root = dom.root();
    return node && root && node->kind == ElementKind::Decision &&
           node->str_attr(attr::KIND) == core::as_str(core::DecisionKind::Plan) && node->parent == root->id;
}

std::optional<std::string_view> plan_text(const core::Dom& dom, NodeId turn) {
    std::optional<std::string_view> last;
    for (const auto* m : dom.children_of_kind(turn, ElementKind::Message)) {
        if (m->str_attr(attr::ROLE) != core::as_str(core::Role::Assistant)) continue;
        if (auto kind = m->str_attr(attr::KIND); kind && *kind != core::as_str(core::MessageKind::Text)) continue;
        if (auto text = trim(m->text); !text.empty()) last = text;
    }
    return last;
}

std::optional<NodeId> open_step(const core::Dom& dom) {
    const auto* root = dom.root();
    if (!root) return std::nullopt;
    std::optional<NodeId> last;
    for (const auto* t : dom.children_of_kind(root->id, ElementKind::Todo))
        if (t->str_attr(attr::STATE) == core::as_str(core::TodoState::InProgress)) last = t->id;
    return last;
}

Result<Outcome> answer(const Send& send, const core::Dom& dom, core::PatchSink& sink, NodeId decision, std::string by,
                       Verdict verdict, PermitPtr permit) {
    if (!is_app_plan(dom, decision))
        return fail(Errc::invalid_argument, core::to_string(decision) + " is not a plan review the app raised");
    const NodeId root = dom.root()->id;
    std::string plan = dom.get(decision)->text;
    std::string_view value = core::answer::APPROVE;
    std::optional<std::string> reason;
    if (const auto* edit = std::get_if<Edit>(&verdict)) value = core::answer::EDIT, reason = edit->plan;
    if (const auto* reject = std::get_if<Reject>(&verdict)) value = core::answer::REJECT, reason = reject->feedback;
    Result<> ok = set(sink, decision, attr::ANSWER, Value::List{Value(value)});
    if (ok && reason) ok = set(sink, decision, attr::REASON, *reason);
    if (ok) ok = set(sink, decision, attr::BY, by);
    if (ok) ok = set(sink, decision, attr::STATUS, core::DecisionStatus::Answered);
    if (ok) ok = set(sink, decision, attr::ENDED, core::now_ms());
    if (!ok) return std::unexpected(ok.error());
    if (const auto* reject = std::get_if<Reject>(&verdict)) {
        auto step = add_step(sink, root, "Revise the plan");
        if (!step) return std::unexpected(step.error());
        return Revise{wrap_prompt("The user rejected the plan. Feedback: " + reject->feedback + "\nRevise the plan."),
                      std::move(permit), *step};
    }
    if (const auto* edit = std::get_if<Edit>(&verdict)) plan = edit->plan;
    if (auto mode = send(contracts::SetMode{core::SessionMode::Normal}); !mode && mode.error().code != Errc::unsupported)
        return std::unexpected(mode.error());
    if (auto r = set(sink, root, attr::MODE, core::SessionMode::Normal); !r) return std::unexpected(r.error());
    permit.reset();
    return Execute{"The user approved this plan. Carry it out now.\n\n" + plan};
}

} // namespace plan

// ---------------------------------------------------------------- turn hooks

namespace hooks {

namespace {

Rule parse_rule(std::string name, fs::path path, std::string_view text) {
    const auto end = text.starts_with("---") ? text.find("\n---", 3) : std::string_view::npos;
    if (end == std::string_view::npos) return {std::move(name), std::move(path), std::nullopt, true, std::string(trim(text))};
    Rule rule{std::move(name), std::move(path), std::nullopt, false, {}};
    std::istringstream front(std::string(text.substr(3, end - 3)));
    for (std::string line; std::getline(front, line);) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const auto key = trim(std::string_view(line).substr(0, colon));
        const auto value = trim(trim(std::string_view(line).substr(colon + 1)), " \t\r\"'");
        if (key == "description" && !value.empty()) rule.description = std::string(value);
        else if (key == "alwaysApply") rule.always = value == "true";
    }
    const auto after = text.substr(end + 4);
    const auto nl = after.find('\n');
    rule.body = nl == std::string_view::npos ? std::string{} : std::string(trim(after.substr(nl + 1)));
    return rule;
}

} // namespace

std::vector<Rule> discover_rules(const fs::path& cwd, const fs::path& home) {
    std::map<std::string, Rule> rules;
    for (const auto& dir : {home / ".omp/agent/rules", cwd / ".omp/rules"}) {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() != ".md") continue;
            std::ifstream in(it->path(), std::ios::binary);
            if (!in) continue;
            std::ostringstream text;
            text << in.rdbuf();
            auto name = it->path().stem().string();
            rules.insert_or_assign(name, parse_rule(name, it->path(), text.str()));
        }
    }
    std::vector<Rule> out;
    for (auto& [_, rule] : rules) out.push_back(std::move(rule));
    return out;
}

std::optional<std::string> rules_context(const std::vector<Rule>& rules) {
    if (rules.empty()) return std::nullopt;
    std::string out = "Rules for this project. Follow them.\n";
    for (const auto& rule : rules)
        if (rule.always) out += "\n## Rule: " + rule.name + "\n" + rule.body + "\n";
    bool listed = false;
    for (const auto& rule : rules) {
        if (rule.always) continue;
        if (!std::exchange(listed, true)) out += "\nRules to read when they apply:\n";
        out += "- " + rule.name + ": " + rule.description.value_or("no description") + " (" + rule.path.string() + ")\n";
    }
    return out;
}

TurnHooks TurnHooks::start(contracts::SessionConfig& config, std::optional<std::string> rules) {
    if (rules) {
        auto& context = config.context ? *config.context : config.context.emplace();
        if (!context.empty()) context += "\n\n";
        context += *rules;
    }
    return resumed(std::move(rules));
}

TurnHooks TurnHooks::resumed(std::optional<std::string> rules) {
    TurnHooks hooks;
    hooks.rules_ = std::move(rules);
    return hooks;
}

std::string TurnHooks::before_turn(std::optional<std::string> rules, std::string_view text) {
    std::string out;
    if (rules != rules_) {
        out += rules ? "[The project rules changed]\n" + *rules + "\n\n" : "[The project rules were removed]\n\n";
        rules_ = std::move(rules);
    }
    if (note_) out += "[Advisor note on your last turn]\n" + *std::exchange(note_, std::nullopt) + "\n\n";
    return out + std::string(text);
}

std::string advisor_prompt(const core::Dom& dom, NodeId turn, std::optional<std::string_view> rules) {
    std::string prompt =
        "You are the advisor of a coding agent. Check the agent's last turn against the project rules and the "
        "user's request: broken rules, bugs, missed parts of the request, risky actions, wrong assumptions. If you "
        "find a problem, write a short note to the agent (at most five sentences) that names it and says what to "
        "do. Only if there is no problem at all, answer with the single word OK.\n";
    if (rules) prompt += "\nProject rules:\n" + std::string(trim(*rules)) + '\n';
    prompt += "\nThe agent's last turn:\n" + turn_transcript(dom, turn) +
              "\nEnd of the turn. Now give your note to the agent, or the single word OK.\n";
    return prompt;
}

std::optional<std::string> advisor_note(std::string_view answer) {
    auto note = trim(trim(answer), " \t\r\n.");
    const bool ok = note.size() == 2 && (note[0] | 0x20) == 'o' && (note[1] | 0x20) == 'k';
    if (note.empty() || ok) return std::nullopt;
    return std::string(trim(answer));
}

Result<NodeId> record_note(core::PatchSink& sink, NodeId turn, std::string_view note) {
    return insert(sink, turn, ElementKind::Message,
                  {{std::string(attr::ROLE), core::Role::System},
                   {std::string(attr::BY), ADVISOR},
                   {std::string(attr::STATUS), core::MessageStatus::Done}},
                  std::string(note));
}

} // namespace hooks

} // namespace loa::session
