#include "session/decisions.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "kit/widgets.hpp"
#include "loa/core/value.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/util.hpp"

namespace loa::ui {
namespace {

namespace attr = core::attr;
namespace json = runtime::json;
using K = core::DecisionKind;
constexpr std::string_view TIMEOUT_BY = "timeout";

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

std::string first_line(std::string_view body) {
    for (const auto& line : qs(body).split(QLatin1Char('\n')))
        if (!line.trimmed().isEmpty()) return line.trimmed().toStdString();
    return {};
}

std::string heading(const core::Dom& dom, K kind) {
    const auto* root = dom.root();
    const auto title = root ? root->str_attr(attr::TITLE) : std::nullopt;
    static constexpr const char* NOTICES[] = {"needs approval", "has a question", "has a plan to review", "needs a form filled in"};
    return std::string(title.value_or("A session")) + " " + NOTICES[int(kind)];
}

std::string lowered(std::string_view s) { return qs(s).toLower().toStdString(); }

// A card's widget: answers on number keys, Enter and Esc while it has focus.
class Card final : public QFrame {
  public:
    std::function<void(int)> pick;
    std::function<void()> confirm, dismiss;

  protected:
    void keyPressEvent(QKeyEvent* e) override {
        if (e->key() >= Qt::Key_1 && e->key() <= Qt::Key_9 && pick) return pick(e->key() - Qt::Key_1);
        if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && confirm) return confirm();
        if (e->key() == Qt::Key_Escape && dismiss) return dismiss();
        QFrame::keyPressEvent(e);
    }
};

} // namespace

std::optional<Decision> Decision::read(const core::Dom& dom, core::NodeId id) {
    const auto* node = dom.get(id);
    if (!node || node->kind != core::ElementKind::Decision) return std::nullopt;
    const auto kind = node->str_attr(attr::KIND).and_then([](auto s) { return core::parse<K>(s); });
    if (!kind) return std::nullopt;
    const auto strings = [&](std::string_view name) {
        std::vector<std::string> out;
        if (const auto* v = node->attr(name))
            for (auto s : v->str_items()) out.emplace_back(s);
        return out;
    };
    const auto text = [&](std::string_view name) { return node->str_attr(name).transform([](auto s) { return std::string(s); }); };
    Decision d{id, *kind, node->str_attr(attr::STATUS).and_then([](auto s) { return core::parse<core::DecisionStatus>(s); }).value_or(core::DecisionStatus::Waiting),
               text(attr::TITLE), text(attr::BY), text(attr::REASON), text(attr::FIELDS), std::nullopt, node->text,
               strings(attr::OPTIONS), strings(attr::ANSWER), strings(attr::DEFAULT), node->bool_attr(attr::MULTI).value_or(false),
               node->int_attr(attr::TIMEOUT_MS), node->int_attr(attr::CREATED)};
    // The tool of the `<call>` named by `call`, else of the enclosing one.
    const core::Node* call = nullptr;
    if (auto c = node->int_attr(attr::CALL); c && *c >= 0)
        if (const auto* named = dom.get(core::NodeId{std::uint64_t(*c)}); named && named->kind == core::ElementKind::Call) call = named;
    for (const auto* a : dom.ancestors(id))
        if (!call && a->kind == core::ElementKind::Call) call = a;
    if (call)
        if (auto t = call->str_attr(attr::TOOL)) d.tool = std::string(*t);
    return d;
}

std::vector<std::pair<std::string, std::string>> Decision::buttons() const {
    switch (kind) {
    case K::Approval: {
        std::vector<std::pair<std::string, std::string>> out{{"Allow once", std::string(core::answer::ALLOW_ONCE)}};
        if (std::ranges::find(options, core::answer::ALLOW_SESSION) != options.end())
            out.emplace_back("Allow for this session", core::answer::ALLOW_SESSION);
        out.emplace_back("Deny", core::answer::DENY);
        return out;
    }
    case K::Plan: return {{"Approve", std::string(core::answer::APPROVE)}, {"Edit", std::string(core::answer::EDIT)}, {"Reject", std::string(core::answer::REJECT)}};
    case K::Question: {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& o : options) out.emplace_back(o, o);
        return out;
    }
    case K::Form: return {};
    }
    return {};
}

std::optional<contracts::Answer> Decision::dismissal(std::string by) const {
    switch (kind) {
    case K::Approval: return contracts::Answer{id, {std::string(core::answer::DENY)}, std::nullopt, std::move(by)};
    case K::Plan: return contracts::Answer{id, {std::string(core::answer::REJECT)}, std::nullopt, std::move(by)};
    case K::Question:
    case K::Form: return contracts::Answer{id, {}, std::nullopt, std::move(by)};
    }
    return std::nullopt;
}

std::optional<contracts::Answer> Decision::timeout_answer(const settings::UnattendedSettings& policy) const {
    const auto by = std::string(TIMEOUT_BY);
    const auto fits = [&](const std::string& v) -> std::optional<std::string> {
        switch (kind) {
        case K::Approval:
            if (v == core::answer::ALLOW_SESSION && std::ranges::find(options, v) == options.end()) return std::string(core::answer::ALLOW_ONCE);
            if (v == core::answer::ALLOW_ONCE || v == core::answer::ALLOW_SESSION || v == core::answer::DENY) return v;
            return std::nullopt;
        case K::Plan: return v == core::answer::APPROVE || v == core::answer::REJECT ? std::optional(v) : std::nullopt;
        case K::Question: {
            // An option label picks that option; anything else is the typed answer.
            const auto it = std::ranges::find_if(options, [&](const auto& o) { return lowered(o) == lowered(v); });
            return it != options.end() ? *it : v;
        }
        case K::Form: {
            auto parsed = json::parse(v);
            if (!parsed || !parsed->is_object()) return std::nullopt;
            auto merged = form_answer(fields.value_or("{}"), {});
            json::Value out = json::Object{};
            if (merged)
                if (auto values = json::parse(*merged); values && values->is_object()) out = std::move(*values);
            for (auto& [k, val] : *parsed->as_object()) out.set(k, val);
            return json::dump(out);
        }
        }
        return std::nullopt;
    };
    if (timeout_ms && !defaults.empty()) {
        if (kind == K::Question && multi && defaults.size() > 1) return contracts::Answer{id, defaults, std::nullopt, by};
        if (defaults.size() == 1)
            if (auto v = fits(defaults[0])) return contracts::Answer{id, {*v}, std::nullopt, by};
    }
    const auto& def = kind == K::Approval ? policy.approval : kind == K::Question ? policy.question : kind == K::Plan ? policy.plan : policy.form;
    if (!def) return std::nullopt;
    auto v = fits(def->answer);
    if (!v) return std::nullopt;
    auto reason = def->reason;
    if (!reason && (*v == core::answer::DENY || *v == core::answer::REJECT))
        reason = def->timeout_secs < 60 ? std::format("Nobody answered within {} s", def->timeout_secs)
                                        : std::format("Nobody answered within {} min", def->timeout_secs / 60);
    return contracts::Answer{id, {*v}, std::move(reason), by};
}

std::string answer_summary(K kind, const std::vector<std::string>& values) {
    if (values.empty()) return "Skipped";
    static const std::map<std::string, std::string, std::less<>> PAST{
        {std::string(core::answer::ALLOW_ONCE), "Allowed"}, {std::string(core::answer::ALLOW_SESSION), "Allowed for this session"},
        {std::string(core::answer::DENY), "Denied"},        {std::string(core::answer::APPROVE), "Approved"},
        {std::string(core::answer::EDIT), "Approved with edits"}, {std::string(core::answer::REJECT), "Rejected"}};
    if (values.size() == 1 && (kind == K::Approval || kind == K::Plan))
        if (auto it = PAST.find(values[0]); it != PAST.end()) return it->second;
    std::string out;
    // A form's answer is one JSON object: shown as `field: value` lines.
    if (auto form = kind == K::Form && values.size() == 1 ? json::parse(values[0]) : json::parse("null"); form && form->as_object()) {
        for (const auto& [name, v] : *form->as_object()) {
            std::string shown;
            if (const auto* items = v.as_array())
                for (const auto& i : *items) shown += (shown.empty() ? "" : ", ") + (i.as_string() ? *i.as_string() : json::dump(i));
            else shown = v.as_string() ? *v.as_string() : json::dump(v);
            out += (out.empty() ? "" : "\n") + name + ": " + shown;
        }
        return out;
    }
    for (const auto& v : values) out += (out.empty() ? "" : ", ") + v;
    return out;
}

Result<std::string> form_answer(std::string_view schema, const std::map<std::string, std::string>& values) {
    auto parsed = json::parse(schema);
    if (!parsed) return fail(Errc::parse, "the form's schema is not JSON: " + parsed.error().msg);
    const auto* props = parsed->find("properties");
    if (!props || !props->as_object()) return fail(Errc::invalid_argument, "the form's schema lists no properties");
    std::set<std::string> required;
    if (const auto* r = parsed->find("required"); r && r->as_array())
        for (const auto& v : *r->as_array())
            if (v.as_string()) required.insert(*v.as_string());
    json::Value out = json::Object{};
    for (const auto& [name, prop] : *props->as_object()) {
        const auto* t = prop.find("type");
        const std::string type = t && t->as_string() ? *t->as_string() : "string";
        auto it = values.find(name);
        std::string raw = it != values.end() ? it->second : std::string();
        if (raw.empty())
            if (const auto* d = prop.find("default")) {
                out.set(name, *d);
                continue;
            }
        if (raw.empty()) {
            if (required.contains(name)) return fail(Errc::invalid_argument, name + " is required");
            continue;
        }
        if (type == "boolean") out.set(name, json::Value(raw == "true"));
        else if (type == "number" || type == "integer") {
            bool ok = false;
            const double v = qs(raw).toDouble(&ok);
            if (!ok || (type == "integer" && v != double(std::int64_t(v)))) return fail(Errc::invalid_argument, name + " must be a number");
            out.set(name, type == "integer" ? json::Value(std::int64_t(v)) : json::Value(v));
        } else if (type == "array") {
            json::Array items;
            for (const auto& part : qs(raw).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) items.emplace_back(part.toStdString());
            out.set(name, json::Value(std::move(items)));
        } else {
            out.set(name, json::Value(raw));
        }
    }
    return json::dump(out);
}

Decisions::Decisions(Workbench& wb) : wb_(wb) {
    wb.decisions = this;
    timer_.setInterval(1000);
    connect(&timer_, &QTimer::timeout, this, &Decisions::tick);
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent& e) {
        using Kind = SessionEvent::Kind;
        if (!e.id) return;
        if (e.kind == Kind::Closed) return void(waiting_.erase(e.id->str()));
        if (e.kind == Kind::DecisionWaiting || e.kind == Kind::DecisionAnswered || e.kind == Kind::Loaded) observe(*e.id);
    });
}

// Tracks the waiting decisions of `session`; announces new ones while the window is in the background.
void Decisions::observe(const SessionId& session) {
    const auto* s = wb_.runtime.get(session.as_str());
    if (!s) return;
    auto& known = waiting_[session.str()];
    std::map<core::NodeId, Waiting> still;
    const bool background = !QApplication::activeWindow();
    for (const auto& node : s->dom.iter()) {
        if (node.kind != core::ElementKind::Decision) continue;
        auto d = Decision::read(s->dom, node.id);
        if (!d || d->status != core::DecisionStatus::Waiting) continue;
        if (auto it = known.find(d->id); it != known.end()) {
            still.emplace(d->id, std::move(it->second));
            continue;
        }
        if (background) {
            const auto lead = d->kind == K::Approval && d->tool ? d->tool : d->title;
            const auto line = first_line(d->body);
            const auto summary = lead ? (*lead + (line.empty() ? "" : ": " + line)) : line;
            async(this, [h = heading(s->dom, d->kind), summary] { return desktop_notify(h, summary); }, [](Result<> r) {
                if (!r) notify(QString::fromStdString(r.error().msg));
            });
        }
        const auto since = d->created.value_or(runtime::time::now_ms());
        still.emplace(d->id, Waiting{std::move(*d), since, false});
    }
    known = std::move(still);
    if (!timer_.isActive()) timer_.start();
}

// Answers the decisions whose deadline passed.
void Decisions::tick() {
    const auto policy = wb_.services.read_config().unattended;
    const auto now = runtime::time::now_ms();
    for (auto& [session, decisions] : waiting_)
        for (auto& [id, w] : decisions) {
            if (w.fired) continue;
            const auto& def = w.decision.kind == K::Approval ? policy.approval : w.decision.kind == K::Question ? policy.question
                              : w.decision.kind == K::Plan   ? policy.plan     : policy.form;
            std::optional<std::int64_t> after = w.decision.timeout_ms;
            if (!after && def) after = std::int64_t(def->timeout_secs * 1000);
            if (!after || w.since + *after > now) continue;
            w.fired = true;
            if (auto a = w.decision.timeout_answer(policy)) answer(SessionId(session), id, std::move(*a));
        }
}

std::size_t Decisions::waiting() const {
    std::size_t n = 0;
    for (const auto& [_, d] : waiting_) n += d.size();
    return n;
}

void Decisions::answer(const SessionId& session, core::NodeId decision, contracts::Answer a) {
    const auto key = std::pair{session.str(), decision};
    if (const auto* s = wb_.runtime.get(session.as_str()))
        for (const auto& route : routes)
            if (route(*s, decision, a)) return;
    if (!sending_.insert(key).second) return;
    // The card stays locked until the DOM records the answer or the call fails.
    wb_.runtime.call(session, "Answer", [a](harness::Engine& h) { return h.answer(a); },
                     [this, key](bool) { sending_.erase(key); });
}

bool Decisions::dismiss() {
    auto* card = dynamic_cast<Card*>(QApplication::focusWidget());
    for (auto* w = QApplication::focusWidget(); w && !card; w = w->parentWidget()) card = dynamic_cast<Card*>(w);
    if (!card || !card->dismiss) return false;
    card->dismiss();
    return true;
}

QWidget* Decisions::card(const core::Dom& dom, core::NodeId id) {
    auto d = Decision::read(dom, id);
    const auto* root = dom.root();
    if (!d || !root) return nullptr;
    const SessionId session(root->str_attr(attr::ID).value_or(""));
    static constexpr const char* VERBS[] = {"needs approval", "asks", "proposes a plan", "needs input"};
    static constexpr Icon ICONS[] = {Icon::TriangleAlert, Icon::CircleDot, Icon::FileText, Icon::SlidersHorizontal};
    auto* card = new Card;
    card->setFocusPolicy(Qt::StrongFocus);
    card->setAccessibleName(QStringLiteral("decision"));
    look(card, d->status == core::DecisionStatus::Waiting ? "attention" : "card");
    auto* box = column(card, Size::m, Size::s);
    auto* head = new QHBoxLayout;
    auto* icon = new QLabel;
    icon->setPixmap(pixmap(ICONS[int(d->kind)], Size::body, Role::warn));
    head->addWidget(icon);
    const auto who = d->kind == K::Approval && d->tool ? QStringLiteral("%1 wants to run").arg(qs(*d->tool)) : QLatin1String(VERBS[int(d->kind)]);
    head->addWidget(label(d->title ? qs(*d->title) : who, "heading"), 1);
    box->addLayout(head);
    // A waiting form's questions are its field labels; its body repeats them.
    if (!d->body.empty() && !(d->kind == K::Form && d->status == core::DecisionStatus::Waiting)) {
        auto* body = label(qs(d->body), d->kind == K::Approval ? "mono" : "body");
        body->setTextFormat(Qt::PlainText);
        body->setWordWrap(true);
        box->addWidget(d->kind == K::Approval ? static_cast<QWidget*>(ui::card(body, "well")) : body);
    }
    if (d->status != core::DecisionStatus::Waiting) {
        auto line = answer_summary(d->kind, d->answer);
        // A multi-line answer (a form's fields) gets the answerer on a line of its own.
        if (d->by) line += (line.find('\n') != std::string::npos ? "\nby " : " by ") +
                           (*d->by == wb_.services.node_key ? std::string("you") : d->by->size() > 16 ? d->by->substr(0, 8) + "\u2026" : *d->by);
        if (d->reason) line += ": " + *d->reason;
        auto* said = label(qs(line), "label", "muted");
        said->setTextFormat(Qt::PlainText);
        said->setWordWrap(true);
        box->addWidget(said);
        return card;
    }
    const bool locked = sending_.contains({session.str(), id});
    const auto by = wb_.services.node_key;
    auto send = [this, session, id](contracts::Answer a) { answer(session, id, std::move(a)); };
    auto* reason = new QLineEdit;
    reason->setPlaceholderText(d->kind == K::Question ? QStringLiteral("Type an answer") : QStringLiteral("Reason (optional)"));
    const auto typed = [reason] { return reason->text().trimmed().isEmpty() ? std::nullopt : std::optional(reason->text().trimmed().toStdString()); };
    auto* buttons = new QHBoxLayout;
    std::vector<QCheckBox*> picks;
    auto* plan_editor = new QPlainTextEdit(qs(d->body));
    plan_editor->hide();
    const auto choose = [=, d = *d](int i) {
        const auto list = d.buttons();
        if (i < 0 || i >= int(list.size())) return;
        const auto& value = list[std::size_t(i)].second;
        if (d.kind == K::Question && d.multi) return picks[std::size_t(i)]->toggle();
        if (d.kind == K::Plan && value == core::answer::EDIT) return plan_editor->setVisible(true), plan_editor->setFocus();
        const bool refusal = value == core::answer::DENY || value == core::answer::REJECT;
        send(contracts::Answer{d.id, {value}, refusal ? typed() : std::nullopt, by});
    };
    const auto list = d->buttons();
    for (int i = 0; i < int(list.size()); ++i) {
        if (d->kind == K::Question && d->multi) {
            auto* c = new QCheckBox(QStringLiteral("%1. %2").arg(i + 1).arg(qs(list[std::size_t(i)].first)));
            picks.push_back(c);
            box->addWidget(c);
            continue;
        }
        auto* b = button(QStringLiteral("%1. %2").arg(i + 1).arg(qs(list[std::size_t(i)].first)), i == 0 ? "primary" : "secondary",
                         [choose, i] { choose(i); });
        b->setEnabled(!locked);
        buttons->addWidget(b);
    }
    std::vector<std::pair<std::string, QWidget*>> fields;
    if (d->kind == K::Form) {
        auto schema = json::parse(d->fields.value_or("{}"));
        auto* form = new QFormLayout;
        if (const auto* props = schema ? schema->find("properties") : nullptr; props && props->as_object())
            for (const auto& [name, prop] : *props->as_object()) {
                const auto* title = prop.find("title");
                const auto* e = prop.find("enum");
                QWidget* w;
                const auto* items = prop.find("items");
                const auto* many = items ? items->find("enum") : nullptr;
                if (const auto* t = prop.find("type"); t && t->as_string() && *t->as_string() == "boolean") {
                    w = new QCheckBox;
                } else if (many && many->as_array()) {
                    w = new QWidget;
                    auto* v = new QVBoxLayout(w);
                    v->setContentsMargins(0, 0, 0, 0);
                    for (const auto& o : *many->as_array()) v->addWidget(new QCheckBox(qs(o.as_string() ? *o.as_string() : json::dump(o))));
                } else if (e && e->as_array()) {
                    auto* combo = new QComboBox;
                    combo->addItem(QString());
                    for (const auto& v : *e->as_array()) combo->addItem(qs(v.as_string() ? *v.as_string() : json::dump(v)));
                    if (const auto* def = prop.find("default"); def && def->as_string()) combo->setCurrentText(qs(*def->as_string()));
                    w = combo;
                } else {
                    w = new QLineEdit;
                }
                form->addRow(qs(title && title->as_string() ? *title->as_string() : name), w);
                fields.emplace_back(name, w);
            }
        box->addLayout(form);
    }
    if (d->kind != K::Form) box->addWidget(reason);
    box->addWidget(plan_editor);
    const auto confirm = [=, d = *d] {
        if (d.kind == K::Plan && plan_editor->isVisible())
            return send(contracts::Answer{d.id, {std::string(core::answer::EDIT)}, plan_editor->toPlainText().toStdString(), by});
        if (d.kind == K::Question && d.multi) {
            std::vector<std::string> values;
            for (std::size_t i = 0; i < picks.size(); ++i)
                if (picks[i]->isChecked()) values.push_back(d.options[i]);
            if (!values.empty()) return send(contracts::Answer{d.id, std::move(values), std::nullopt, by});
        }
        if (d.kind == K::Form) {
            std::map<std::string, std::string> values;
            for (const auto& [name, w] : fields) {
                if (auto* c = qobject_cast<QCheckBox*>(w)) values[name] = c->isChecked() ? "true" : "false";
                else if (auto* c = qobject_cast<QComboBox*>(w)) values[name] = c->currentText().toStdString();
                else if (auto* l = qobject_cast<QLineEdit*>(w)) values[name] = l->text().toStdString();
                else
                    for (auto* c : w->findChildren<QCheckBox*>())
                        if (c->isChecked()) values[name] += (values[name].empty() ? "" : "\n") + c->text().toStdString();
            }
            auto r = form_answer(d.fields.value_or("{}"), values);
            if (!r) return notify(QString::fromStdString(r.error().msg));
            return send(contracts::Answer{d.id, {*r}, std::nullopt, by});
        }
        if (d.kind == K::Question)
            if (auto t = typed()) return send(contracts::Answer{d.id, {*t}, std::nullopt, by});
    };
    if (d->kind == K::Form || (d->kind == K::Question && d->multi) || d->kind == K::Plan || d->kind == K::Question)
        buttons->addWidget(button(d->kind == K::Plan ? QStringLiteral("Send edits") : QStringLiteral("Submit"), "accent", confirm));
    if (d->kind == K::Question || d->kind == K::Form)
        buttons->addWidget(button(QStringLiteral("Skip"), "ghost", [send, by, id] { send(contracts::Answer{id, {}, std::nullopt, by}); }));
    buttons->addStretch(1);
    box->addLayout(buttons);
    connect(reason, &QLineEdit::returnPressed, card, confirm);
    card->pick = choose;
    card->confirm = confirm;
    card->dismiss = [=, d = *d] {
        if (plan_editor->isVisible()) return plan_editor->hide();
        if (auto a = d.dismissal(by)) send(contracts::Answer{d.id, a->values, d.kind == K::Approval || d.kind == K::Plan ? typed() : std::nullopt, by});
    };
    if (locked) card->setEnabled(false);
    return card;
}

} // namespace loa::ui
