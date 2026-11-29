#include "settings/projects.hpp"

#include <algorithm>
#include <format>

#include <QCheckBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QTimer>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "kit/text.hpp"
#include "kit/widgets.hpp"
#include "loa/core/schema.hpp"
#include "loa/harness/harness.hpp"
#include "loa/session/session.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/util.hpp"
#include "session/runtime.hpp"

namespace loa::ui {

namespace {

namespace lp = loa::projects;
using Row = harness::ProjectSession;

// Decisions shown under a digest summary.
constexpr std::size_t SHOWN_DECISIONS = 3;
// The screen id `MainWindow` shows project tabs for.
const QString SCREEN = QStringLiteral("project");
const QString FORM_SCREEN = QStringLiteral("new-project");

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }
std::string trimmed(const QString& s) { return s.trimmed().toStdString(); }
std::string trim_end(const QString& s) {
    auto t = s;
    while (!t.isEmpty() && t.back().isSpace()) t.chop(1);
    return t.toStdString();
}
bool is_dir(const std::filesystem::path& p) {
    std::error_code ec;
    return std::filesystem::is_directory(p, ec);
}
QString count(std::size_t n, const char* one, const char* many) {
    return n == 1 ? QStringLiteral("1 %1").arg(QLatin1String(one)) : QStringLiteral("%1 %2").arg(n).arg(QLatin1String(many));
}

// A widget with a margin-less layout of `spacing`.
template <class Layout = QVBoxLayout>
QWidget* box(Size spacing = Size::s, Layout** out = nullptr) {
    auto* w = new QWidget;
    auto* l = new Layout(w);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(theme().size(spacing));
    if (out) *out = l;
    return w;
}
QLayout* lay(QWidget* w) { return w->layout(); }
void reset(QWidget* w) { clear(w->layout()); }

QWidget* section(const QString& title, const QString& hint, std::vector<QWidget*> body) {
    auto* w = box();
    lay(w)->addWidget(label(title, "heading"));
    if (!hint.isEmpty()) {
        auto* h = label(hint, "label", "muted");
        h->setWordWrap(true);
        lay(w)->addWidget(h);
    }
    for (auto* b : body) lay(w)->addWidget(b);
    return w;
}

// A row: `lead` widgets, then `trail` at the right.
QWidget* bar(std::vector<QWidget*> lead, std::vector<QWidget*> trail) {
    QHBoxLayout* l = nullptr;
    auto* w = box<QHBoxLayout>(Size::s, &l);
    // The first lead widget takes the free width, so fields fill the row and text wraps before buttons hide.
    for (auto* x : lead) l->addWidget(x, x == lead.front() ? 1 : 0);
    if (lead.empty()) l->addStretch(1);
    for (auto* x : trail) l->addWidget(x);
    return w;
}

QPlainTextEdit* editor(const QString& placeholder) {
    auto* e = new QPlainTextEdit;
    e->setPlaceholderText(placeholder);
    e->setMinimumHeight(theme().size(Size::xl) * 6);
    return e;
}

void set_text(QPlainTextEdit* e, const std::string& text) {
    const QSignalBlocker block(e);
    e->setPlainText(qs(text));
}

// The omp harness: its catalog id, and the root attribute its importer and resume use for the native file.
constexpr std::string_view OMP = "omp";
constexpr std::string_view X_SESSION_FILE = "x-omp-session-file";

// The omp sessions of `folder` not yet imported. Blocks.
std::expected<std::vector<Row>, std::string> scan(const std::shared_ptr<models::Service>& models, const lp::Service& service,
                                                  const std::filesystem::path& folder) {
    auto files = models->files();
    if (!files) return std::unexpected(files.error().to_string());
    auto rows = harness::project_history(files->agent_dir, folder);
    if (!rows) return std::unexpected(rows.error().to_string());
    if (rows->empty()) return std::move(*rows);
    auto imported = service.native_sessions(OMP);
    if (!imported) return std::unexpected(imported.error().to_string());
    std::erase_if(*rows, [&](const Row& r) { return imported->contains(r.id); });
    return std::move(*rows);
}

// Deletes the terminal conversation `id` of `folder`. Blocks.
std::expected<void, std::string> erase(const std::shared_ptr<models::Service>& models, const std::filesystem::path& folder,
                                       const std::string& id) {
    auto files = models->files();
    if (!files) return std::unexpected(files.error().to_string());
    if (auto r = harness::delete_project_session(files->agent_dir, folder, id); !r) return std::unexpected(r.error().to_string());
    return {};
}

// Imports the terminal conversation `row` of `folder` into `project`; the session id.
std::expected<std::string, std::string> import_row(const session::Library& library, const lp::Service& service,
                                                   const std::string& owner, const std::string& project,
                                                   const std::filesystem::path& folder, const Row& row) {
    const auto* omp = harness::find(OMP);
    if (!omp || !omp->native) return std::unexpected(std::string("This build has no omp importer"));
    auto known = service.native_sessions(OMP);
    if (!known) return std::unexpected(known.error().to_string());
    if (auto it = known->find(row.id); it != known->end()) return it->second;
    auto cwd = runtime::fs::canonicalize(folder);
    if (!cwd) return std::unexpected(cwd.error().to_string());
    const auto id = std::format("loa-{}-{}", runtime::time::now_ms(), runtime::text::uuid_v4(true));
    auto imported = library.import_staged(id, owner, project, [&](const std::filesystem::path& staged,
                                                                  const std::filesystem::path& target,
                                                                  core::PatchSink& sink) -> Result<> {
        constexpr std::string_view name = "terminal-history.jsonl";
        const auto copy = staged / name;
        std::error_code ec;
        std::filesystem::copy_file(row.path, copy, ec);
        if (!ec)
            std::filesystem::permissions(copy, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                         std::filesystem::perm_options::replace, ec);
        if (ec) return loa::fail(Errc::io, row.path.string() + ": " + ec.message());
        auto found = harness::project_session(copy, *cwd);
        if (!found) return std::unexpected(found.error());
        if (!*found || (*found)->id != row.id)
            return loa::fail(Errc::conflict, "The terminal session changed since this project was opened");
        if (auto r = omp->native->import(copy, sink); !r) return r;
        // The importer inserts the session root first.
        for (auto draft : {core::Draft::set(core::NodeId{1}, std::string(X_SESSION_FILE), (target / name).string()),
                           core::Draft::set(core::NodeId{1}, std::string(core::attr::CWD), cwd->string())})
            if (auto c = sink.commit(std::move(draft)); !c) return std::unexpected(c.error());
        return {};
    });
    if (!imported) return std::unexpected(imported.error().to_string());
    return id;
}

} // namespace

// ---- wiring ---------------------------------------------------------------------------------------

Projects::Projects(Workbench& wb) : wb_(wb), root_(new QVBoxLayout(this)) {
    root_->setContentsMargins(0, 0, 0, 0);
    wb.projects = this;
    auto summarize = wb.services.summarize;
    if (!summarize)
        summarize = [](auto, const auto&, const auto&) -> Result<std::pair<std::string, std::optional<std::string>>> {
            return loa::fail(Errc::unsupported, "No summarizer: omp isn't installed");
        };
    const auto& library = *wb.services.library;
    auto service = std::make_shared<lp::Service>(wb.services.bus, library.root(), wb.services.data / "projects",
                                                 std::move(summarize), lp::ServiceConfig{},
                                                 [self = QPointer<Projects>(this)](const lp::RebuildOutcome& o) {
                                                     post(self.data(), [self, o] { self->on_rebuilt(o); });
                                                 });
    tools_ = service->tools();
    service_ = std::move(service);
    wb.runtime.contribute.push_back([this](contracts::SessionConfig& config, const Target& target) {
        if (target.caps && target.caps->host_tools) config.host_tools.insert(config.host_tools.end(), tools_.begin(), tools_.end());
        if (target.resume) return;
        std::scoped_lock lock(mutex_);
        if (auto chat = std::exchange(new_chat_, std::nullopt)) {
            config.project = std::move(chat->project);
            if (chat->cwd) config.cwd = std::move(*chat->cwd);
        }
        if (!config.project) return;
        auto it = contexts_.find(*config.project);
        if (it == contexts_.end() || !it->second) return;
        config.context = config.context ? *config.context + "\n\n" + *it->second : *it->second;
    });
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, &Projects::on_event);
    register_commands();
    refresh_list();
}

Projects::~Projects() = default;

void Projects::register_commands() {
    wb_.commands.add({.id = QStringLiteral("projects.new"), .title = QStringLiteral("New project"),
                      .section = QStringLiteral("Projects"), .run = [this](const QString&) { create(); }});
    wb_.commands.add({.id = QStringLiteral("projects.open"), .title = QStringLiteral("Open project"),
                      .section = QStringLiteral("Projects"), .run = [](const QString&) {}, .each = [this] {
                          std::vector<Command> out;
                          for (const auto& p : list_)
                              out.push_back({.id = QStringLiteral("projects.open:") + qs(p.name),
                                             .title = QStringLiteral("Open project: ") + qs(p.name),
                                             .section = QStringLiteral("Projects"),
                                             .run = [this, name = p.name](const QString&) { open(name); }});
                          return out;
                      }});
}

void Projects::on_event(const SessionEvent& e) {
    using K = SessionEvent::Kind;
    switch (e.kind) {
    case K::TurnEnded:
        if (e.id) service_->notify(e.id->as_str());
        refresh_list();
        if (!project_.empty() && wb_.window->screen() == SCREEN) load_overview();
        break;
    case K::Compaction:
        if (e.id) service_->notify(e.id->as_str());
        break;
    case K::Activated:
    case K::Closed: refresh_list(); break;
    case K::Patch: {
        // A session moved between projects.
        const auto* set = e.patch ? std::get_if<core::op::Set>(&e.patch->op) : nullptr;
        if (set && set->name == core::attr::PROJECT) refresh_list();
        break;
    }
    default: break;
    }
}

void Projects::on_rebuilt(const lp::RebuildOutcome& o) {
    if (o.skipped) return;
    if (!o.error.empty()) notify(qs(std::format("Digest of session {} failed: {}", o.session, o.error)));
    else refresh_contexts();
    if (!project_.empty()) load_overview();
}

void Projects::refresh_list() {
    async(this, [s = service_] { return s->projects(); }, [this](Result<std::vector<lp::ProjectSummary>> r) {
        if (!r) return report(u"Can't list projects", r.error());
        list_ = std::move(*r);
        std::vector<std::string> names;
        for (const auto& p : list_) names.push_back(p.name);
        if (wb_.window) wb_.window->sidebar().set_projects(names);
        for (const auto& n : names) {
            std::scoped_lock lock(mutex_);
            if (!contexts_.contains(n)) refresh_context(n);
        }
    });
}

void Projects::refresh_context(const std::string& project) {
    async(this, [s = service_, project] { return s->context(project, std::nullopt, ""); },
          [this, project](Result<std::optional<std::string>> r) {
              if (!r) return report(QStringLiteral("Can't build the context of project %1").arg(qs(project)), r.error());
              std::scoped_lock lock(mutex_);
              contexts_.insert_or_assign(project, std::move(*r));
          });
}

void Projects::refresh_contexts() {
    std::vector<std::string> names;
    {
        std::scoped_lock lock(mutex_);
        for (const auto& [n, _] : contexts_) names.push_back(n);
    }
    for (const auto& n : names) refresh_context(n);
}

std::optional<std::filesystem::path> Projects::folder(const std::string& project) const {
    auto it = std::ranges::find(list_, project, &lp::ProjectSummary::name);
    if (it == list_.end() || !it->cwd || !is_dir(*it->cwd)) return std::nullopt;
    return std::filesystem::path(*it->cwd);
}

void Projects::activate(const std::string& project) {
    wb_.runtime.set_project(project);
    if (auto f = folder(project)) wb_.runtime.set_cwd(*f);
}

void Projects::set_content(QWidget* page) {
    if (content_) content_->deleteLater();
    content_ = scroller(page);
    root_->addWidget(content_);
}

// ---- actions from the sidebar --------------------------------------------------------------------

void Projects::open(const std::string& project) {
    activate(project);
    creating_ = false;
    if (project_ != project) {
        project_ = project;
        overview_.reset();
        ideas_file_.reset();
        pinned_.clear();
        saving_ = ideas_changed_ = reloading_ = confirm_delete_ = false;
        error_.reset();
        history_ = History{.scan = history_.scan + 1};
    }
    build_page();
    wb_.window->sidebar().shown_project = project;
    wb_.window->sidebar().refresh();
    wb_.window->show_screen(SCREEN, this);
    load_overview();
}

void Projects::new_session_in(const std::string& project) { new_chat(project, folder(project)); }

void Projects::new_chat(const std::string& project, std::optional<std::filesystem::path> cwd) {
    {
        std::scoped_lock lock(mutex_);
        new_chat_ = NewChat{project, std::move(cwd)};
    }
    if (wb_.window->screen() == SCREEN) wb_.window->close_screen();
    wb_.runtime.start();
    // A start that never reached `contribute` (no harness) leaves no claim behind.
    QTimer::singleShot(0, this, [this] {
        std::scoped_lock lock(mutex_);
        if (!wb_.runtime.starting()) new_chat_.reset();
    });
}

void Projects::ask_delete(const std::string& project) {
    open(project);
    confirm_delete_ = true;
    refresh();
}

void Projects::move(const std::string& session, std::optional<std::string> project) {
    async(this, [s = service_, session, project] {
        return s->move_session(session, project ? std::optional<std::string_view>(*project) : std::nullopt);
    }, [this](Result<> r) {
        if (!r) return report(u"Can't move the session", r.error());
        refresh_list();
    });
}

// ---- the project screen ---------------------------------------------------------------------------

void Projects::build_page() {
    auto* page = new QWidget;
    column(page, Size::l, Size::xl);
    header_ = box();
    delete_box_ = box();
    history_box_ = box();
    loading_ = label(QStringLiteral("Loading project…"), "label", "muted");
    instructions_ = editor(QStringLiteral("Conventions, constraints, where things live…"));
    ideas_ = editor(QStringLiteral("Features to try, open questions, plans…"));
    ideas_notice_ = box();
    share_ideas_ = new QCheckBox(QStringLiteral("Use ideas as agent context"));
    pins_box_ = box();
    pin_path_ = new QLineEdit;
    pin_path_->setPlaceholderText(QStringLiteral("Path of a file every chat should know about"));
    pin_note_ = new QLineEdit;
    pin_note_->setPlaceholderText(QStringLiteral("Why it matters (optional)"));
    digest_model_ = new QLineEdit;
    digest_model_->setPlaceholderText(QStringLiteral("@smol"));
    digest_model_->setMaximumWidth(theme().size(Size::label_column) * 2);
    actions_ = box();
    sessions_box_ = box();
    for (auto* e : {instructions_, ideas_}) connect(e, &QPlainTextEdit::textChanged, this, &Projects::refresh_actions);
    connect(digest_model_, &QLineEdit::textChanged, this, &Projects::refresh_actions);
    connect(share_ideas_, &QCheckBox::toggled, this, &Projects::refresh_actions);
    for (auto* e : {pin_path_, pin_note_}) connect(e, &QLineEdit::returnPressed, this, &Projects::add_pin);

    auto* pin_add = button(QStringLiteral("Pin"), "secondary", [this] { add_pin(); });
    settings_box_ = box(Size::l);
    for (auto* w : {section(QStringLiteral("Shared instructions"),
                            QStringLiteral("Given to every chat in this project, like a CLAUDE.md for the whole project."), {instructions_}),
                    section(QStringLiteral("Ideas"), QStringLiteral("Your own notes and ideas for this project. Chats see them only while shared."),
                            {ideas_notice_, ideas_, share_ideas_}),
                    section(QStringLiteral("Pinned files"), {}, {pins_box_, bar({pin_path_, pin_note_}, {pin_add})}),
                    section(QStringLiteral("Digest model"),
                            QStringLiteral("Model or role that writes session digests. Empty uses omp's smol role."), {digest_model_}),
                    actions_})
        lay(settings_box_)->addWidget(w);
    for (auto* w : {header_, delete_box_, history_box_, static_cast<QWidget*>(loading_), settings_box_,
                    section(QStringLiteral("Sessions"),
                            QStringLiteral("Each session's digest is shared with new chats in this project. Turn a session off to keep it out."),
                            {sessions_box_})})
        page->layout()->addWidget(w);
    static_cast<QVBoxLayout*>(page->layout())->addStretch(1);
    // The page takes the pane's width: no child's minimum may widen it past the viewport.
    page->layout()->setSizeConstraint(QLayout::SetNoConstraint);
    page->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    set_content(page);
    seed_editors(false);
    refresh();
}

void Projects::load_overview() {
    const auto request = ++request_;
    async(this, [s = service_, p = project_] { return s->overview(p); },
          [this, request](Result<lp::ProjectOverview> r) { overview_loaded(request, std::move(r)); });
}

void Projects::overview_loaded(std::uint64_t request, Result<lp::ProjectOverview> result) {
    if (request != request_ || creating_ || !instructions_) return;
    if (!result) {
        error_ = qs(std::format("Can't load project {}: {}", project_, result.error().to_string()));
        reloading_ = false;
        return refresh();
    }
    const bool keep = dirty();
    const bool keep_ideas = ideas_edit().has_value() && ideas_file_;
    overview_ = std::move(*result);
    reloading_ = false;
    if (!keep) seed_editors(false);
    else if (!keep_ideas) seed_editors(true);
    if (!keep_ideas) {
        ideas_changed_ = false;
        if (overview_->ideas) ideas_file_ = overview_->ideas->file;
        else ideas_file_.reset();
    }
    std::optional<std::filesystem::path> dir = overview_->settings.folder;
    if (dir && !is_dir(*dir)) dir.reset();
    if (dir != history_.folder || (!history_.loading && !history_.error && history_.rows.empty() && dir)) scan_history(dir);
    refresh();
}

// The editors show the stored settings (only the notes with `ideas_only`).
void Projects::seed_editors(bool ideas_only) {
    const auto* ideas = overview_ && overview_->ideas ? &overview_->ideas->text : nullptr;
    set_text(ideas_, ideas ? *ideas : std::string());
    if (ideas_only) return;
    const auto s = overview_ ? overview_->settings : lp::ProjectSettings{};
    set_text(instructions_, s.instructions);
    pinned_ = s.pinned;
    const QSignalBlocker b1(digest_model_), b2(share_ideas_);
    digest_model_->setText(qs(s.digest_model.value_or("")));
    share_ideas_->setChecked(s.ideas_in_context);
}

void Projects::refresh() {
    const bool loaded = overview_.has_value();
    loading_->setVisible(!loaded);
    settings_box_->setVisible(loaded);
    sessions_box_->parentWidget()->setVisible(loaded);
    ideas_->setReadOnly(!loaded || !overview_->ideas || reloading_);
    reset(ideas_notice_);
    if (loaded && !overview_->ideas) lay(ideas_notice_)->addWidget(label(qs(overview_->ideas.error().to_string()), "caption", "danger"));
    if (ideas_changed_)
        lay(ideas_notice_)->addWidget(bar({label(QStringLiteral("Changed outside Loa — reload before saving"), "caption", "danger")},
                                          {button(QStringLiteral("Reload"), "secondary", [this] { reload_ideas(); })}));
    if (reloading_) lay(ideas_notice_)->addWidget(label(QStringLiteral("Reloading the notes…"), "caption", "muted"));
    refresh_header();
    refresh_history();
    refresh_pins();
    refresh_actions();
    refresh_sessions();
    refresh_delete();
}

void Projects::refresh_header() {
    reset(header_);
    const auto cwd = overview_ ? overview_->cwd : std::nullopt;
    auto* left = box(Size::xs);
    QHBoxLayout* t = nullptr;
    auto* title = box<QHBoxLayout>(Size::s, &t);
    auto* icon = new QLabel;
    icon->setPixmap(qicon(Icon::Folder, Size::title).pixmap(theme().size(Size::title)));
    t->addWidget(icon);
    auto* name = label(qs(project_), "title");
    name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    t->addWidget(name, 1);
    auto* chat = button(QStringLiteral("New chat"), "secondary", [this] {
        std::optional<std::filesystem::path> dir;
        if (overview_ && overview_->cwd) dir = *overview_->cwd;
        new_chat(project_, dir);
    });
    chat->setIcon(qicon(Icon::Plus, Size::body));
    t->addWidget(chat);
    lay(left)->addWidget(title);
    if (overview_) {
        auto details = QStringLiteral("%1  ·  %2").arg(cwd ? qs(*cwd) : QStringLiteral("No folder"),
                                                      count(overview_->sessions.size(), "session", "sessions"));
        // Break paths after each '/' so the header reflows in a narrow pane; the path sits above its button.
        auto* path = label(details.replace(QLatin1Char('/'), QStringLiteral("/\u200B")), "caption", "muted");
        path->setWordWrap(true);
        path->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        lay(left)->addWidget(path);
        lay(left)->addWidget(bar({button(cwd ? QStringLiteral("Change folder…") : QStringLiteral("Set folder…"), "ghost",
                                         [this] { change_folder(); })},
                                 {}));
    }
    lay(header_)->addWidget(left);
}

void Projects::refresh_pins() {
    reset(pins_box_);
    if (pinned_.empty())
        lay(pins_box_)->addWidget(label(QStringLiteral("No pinned files. Type the path of a file every chat should know about."), "label", "muted"));
    for (std::size_t i = 0; i < pinned_.size(); ++i) {
        const auto& p = pinned_[i];
        auto text = p.note ? QStringLiteral("%1  ·  %2").arg(qs(p.path), qs(*p.note)) : qs(p.path);
        auto* pin = label(text, "label");
        pin->setWordWrap(true);
        pin->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        lay(pins_box_)->addWidget(bar({pin}, {icon_button(Icon::X, QStringLiteral("Unpin"), [this, i] {
                                          if (i < pinned_.size()) pinned_.erase(pinned_.begin() + std::ptrdiff_t(i));
                                          refresh_pins();
                                          refresh_actions();
                                      })}));
    }
}

void Projects::add_pin() {
    const auto path = trimmed(pin_path_->text());
    const auto note = trimmed(pin_note_->text());
    if (path.empty() || std::ranges::any_of(pinned_, [&](const auto& p) { return p.path == path; })) return;
    pinned_.push_back({path, note.empty() ? std::nullopt : std::optional(note)});
    pin_path_->clear();
    pin_note_->clear();
    refresh_pins();
    refresh_actions();
}

void Projects::refresh_actions() {
    if (!actions_) return;
    reset(actions_);
    const bool d = dirty();
    std::vector<QWidget*> lead, trail;
    if (error_) lead.push_back(label(*error_, "caption", "danger"));
    else if (!d && !saving_) lead.push_back(label(QStringLiteral("All changes saved"), "caption", "muted"));
    if (d) trail.push_back(button(QStringLiteral("Revert"), "ghost", saving_ ? Callback{} : Callback([this] { revert(); })));
    trail.push_back(button(saving_ ? QStringLiteral("Saving…") : QStringLiteral("Save"), "primary",
                           d && !saving_ && !reloading_ ? Callback([this] { save(); }) : Callback{}));
    lay(actions_)->addWidget(bar(lead, trail));
}

lp::ProjectSettings Projects::draft() const {
    lp::ProjectSettings s;
    s.instructions = trim_end(instructions_->toPlainText());
    s.pinned = pinned_;
    if (auto m = trimmed(digest_model_->text()); !m.empty()) s.digest_model = m;
    if (overview_) s.folder = overview_->settings.folder;
    s.ideas_in_context = share_ideas_->isChecked();
    return s;
}

std::optional<std::string> Projects::ideas_edit() const {
    if (!overview_ || !overview_->ideas) return std::nullopt;
    auto text = ideas_->toPlainText().toStdString();
    if (text == overview_->ideas->text) return std::nullopt;
    return text;
}

bool Projects::dirty() const {
    if (!overview_ || !instructions_) return false;
    return overview_->settings != draft() || ideas_edit().has_value();
}

void Projects::save() {
    if (!dirty() || saving_ || reloading_) return;
    saving_ = true;
    error_.reset();
    auto settings = draft();
    auto notes = ideas_file_ ? ideas_edit() : std::nullopt;
    std::optional<std::pair<runtime::fs::Snapshot, std::string>> ideas;
    if (notes) ideas.emplace(*ideas_file_, *notes);
    refresh_actions();
    async(this, [s = service_, p = project_, settings, ideas] { return s->save_settings(p, settings, ideas); },
          [this, p = project_, settings, notes](Result<std::optional<runtime::fs::Snapshot>> r) {
              if (p == project_) saved(settings, notes, std::move(r));
              // Also after a failure: the settings may be stored while the notes weren't.
              refresh_context(p);
          });
}

void Projects::saved(lp::ProjectSettings settings, std::optional<std::string> notes, Result<std::optional<runtime::fs::Snapshot>> r) {
    saving_ = false;
    const bool conflict = (!r && r.error().code == Errc::conflict) || (r && notes && !*r);
    if (!r && !conflict) {
        error_ = qs(r.error().to_string());
        return refresh_actions();
    }
    error_.reset();
    if (overview_) overview_->settings = std::move(settings);
    if (conflict) ideas_changed_ = true;
    else if (notes && overview_ && overview_->ideas) {
        overview_->ideas->text = *notes;
        ideas_file_ = std::move(**r);
    }
    refresh();
}

void Projects::revert() {
    seed_editors(false);
    error_.reset();
    refresh_pins();
    refresh_actions();
}

void Projects::reload_ideas() {
    if (reloading_) return;
    ideas_changed_ = false;
    reloading_ = true;
    ideas_file_.reset();
    refresh();
    load_overview();
}

void Projects::refresh_sessions() {
    reset(sessions_box_);
    if (!overview_) return;
    if (overview_->sessions.empty())
        return lay(sessions_box_)->addWidget(label(QStringLiteral("No sessions in this project yet."), "label", "muted"));
    auto* list = box(Size::xs);
    for (const auto& s : overview_->sessions) {
        const bool titled = s.title && s.title->find_first_not_of(" \t\r\n") != std::string::npos;
        QString meta = s.harness ? qs(*s.harness) + QStringLiteral("  ·  ") : QString();
        meta += count(s.turns, "turn", "turns") + QStringLiteral("  ·  ") + format_age(s.last_active);
        QString state = QStringLiteral("no digest yet");
        if (s.excluded) state = QStringLiteral("not in context");
        else if (s.digest_state == lp::DigestState::Fresh)
            state = s.digest_model ? QStringLiteral("digest by ") + qs(*s.digest_model) : QStringLiteral("digest up to date");
        else if (s.digest_state == lp::DigestState::Stale) state = QStringLiteral("digest out of date");
        auto* row = row_button(titled ? qs(*s.title) : QStringLiteral("Untitled session"), meta + QStringLiteral("  ·  ") + state,
                               false, [this, id = s.id] {
                                   wb_.window->close_screen();
                                   if (auto r = wb_.runtime.open(SessionId(id)); !r) report(u"Can't open the session", r.error());
                               });
        auto* include = new QCheckBox(QStringLiteral("In context"));
        include->setChecked(!s.excluded);
        connect(include, &QCheckBox::toggled, this, [this, id = s.id](bool on) { set_included(id, on); });
        auto* item = box(Size::xs);
        lay(item)->addWidget(bar({row}, {include}));
        if (s.digest) {
            auto* sum = label(qs(s.digest->summary), "label", "muted");
            sum->setWordWrap(true);
            lay(item)->addWidget(sum);
            for (std::size_t i = 0; i < s.digest->decisions.size() && i < SHOWN_DECISIONS; ++i)
                lay(item)->addWidget(label(QStringLiteral("• ") + qs(s.digest->decisions[i]), "caption", "muted"));
        }
        lay(list)->addWidget(item);
    }
    lay(sessions_box_)->addWidget(card(list));
}

void Projects::set_included(const std::string& session, bool included) {
    if (!overview_) return;
    auto it = std::ranges::find(overview_->sessions, session, &lp::SessionRow::id);
    if (it == overview_->sessions.end() || it->excluded == !included) return;
    it->excluded = !included;
    async(this, [s = service_, session, included] { return s->set_excluded(session, !included); },
          [this, p = project_](Result<bool> r) {
              if (!r) error_ = QStringLiteral("Can't change the session's context toggle: ") + qs(r.error().to_string());
              if (p == project_) load_overview();
              refresh_context(p);
          });
}

void Projects::refresh_delete() {
    reset(delete_box_);
    if (!overview_) return;
    const auto n = overview_->sessions.size();
    QString kept = QStringLiteral("Its instructions, ideas and pins are removed.");
    if (n == 1) kept += QStringLiteral(" Its session is kept, in no project.");
    else if (n > 1) kept += QStringLiteral(" Its %1 sessions are kept, in no project.").arg(n);
    QWidget* actions = nullptr;
    if (confirm_delete_)
        actions = bar({label(QStringLiteral("Delete %1?").arg(qs(project_)), "caption", "danger")},
                      {button(QStringLiteral("Cancel"), "ghost", [this] { confirm_delete_ = false, refresh_delete(); }),
                       button(QStringLiteral("Delete"), "danger", [this] {
                           confirm_delete_ = false;
                           remove(project_);
                       })});
    else
        actions = bar({}, {button(QStringLiteral("Delete project"), "danger", [this] { confirm_delete_ = true, refresh_delete(); })});
    auto* body = section(QStringLiteral("Delete project"), kept, {actions});
    // Always last on the page; the confirmation replaces it in place, scrolled into view.
    auto* page = static_cast<QVBoxLayout*>(delete_box_->parentWidget()->layout());
    if (page->indexOf(delete_box_) != page->count() - 1) page->removeWidget(delete_box_), page->addWidget(delete_box_);
    lay(delete_box_)->addWidget(confirm_delete_ ? static_cast<QWidget*>(card(body)) : body);
    if (auto* scroll = qobject_cast<QScrollArea*>(content_); scroll && confirm_delete_)
        QTimer::singleShot(0, scroll, [scroll, box = QPointer<QWidget>(delete_box_)] {
            if (box) scroll->ensureWidgetVisible(box);
        });
}

void Projects::remove(const std::string& project) {
    if (!changing_.insert(project).second || history_.busy)
        return notify(QStringLiteral("Wait for the current project operation to finish"));
    async(this, [s = service_, project] { return s->remove(project); }, [this, project](Result<std::size_t> r) {
        changing_.erase(project);
        if (!r) return report(QStringLiteral("Can't delete project %1").arg(qs(project)), r.error());
        {
            std::scoped_lock lock(mutex_);
            contexts_.erase(project);
        }
        if (project_ == project) {
            project_.clear();
            if (wb_.window->screen() == SCREEN) wb_.window->close_screen();
        }
        if (wb_.runtime.project() == project) wb_.runtime.set_project(std::nullopt);
        refresh_list();
    });
}

void Projects::change_folder() {
    const auto cwd = overview_ ? overview_->cwd : std::nullopt;
    const auto start = cwd ? qs(*cwd) : QString::fromStdString(wb_.runtime.cwd().string());
    const auto picked = QFileDialog::getExistingDirectory(this, QStringLiteral("Project folder"), start);
    if (picked.isEmpty()) return;
    const auto project = project_;
    if (history_.busy || !changing_.insert(project).second)
        return notify(QStringLiteral("Wait for the current project operation to finish, then choose the folder again"));
    async(this, [s = service_, project, dir = std::filesystem::path(picked.toStdString())] { return s->set_folder(project, dir); },
          [this, project](Result<std::filesystem::path> r) {
              changing_.erase(project);
              if (!r) return report(QStringLiteral("Can't change the folder of %1").arg(qs(project)), r.error());
              // New chats in the active project start in its new folder.
              if (wb_.runtime.project() == project) wb_.runtime.set_cwd(*r);
              refresh_list();
              if (project_ == project) load_overview();
          });
}

// ---- terminal history -----------------------------------------------------------------------------

void Projects::scan_history(std::optional<std::filesystem::path> dir) {
    const auto id = ++history_.scan;
    history_.folder = dir;
    history_.rows.clear();
    history_.error.reset();
    history_.loading = dir && wb_.services.models;
    refresh_history();
    if (!history_.loading) return;
    async(this, [m = wb_.services.models, s = service_, d = *dir] { return scan(m, *s, d); }, [this, id](std::expected<std::vector<Row>, std::string> r) {
        if (id != history_.scan) return;
        history_.loading = false;
        if (r) history_.rows = std::move(*r);
        else history_.error = std::move(r.error());
        if (history_.confirm && std::ranges::find(history_.rows, *history_.confirm, &Row::id) == history_.rows.end())
            history_.confirm.reset();
        refresh_history();
    });
}

void Projects::refresh_history() {
    if (!history_box_) return;
    reset(history_box_);
    if (!history_.folder || !wb_.services.models) return;
    QWidget* content = nullptr;
    if (history_.loading) content = label(QStringLiteral("Loading terminal history…"), "label", "muted");
    else if (history_.error) content = label(qs(*history_.error), "label", "danger");
    else if (history_.rows.empty()) content = label(QStringLiteral("No saved terminal conversations."), "label", "muted");
    else {
        auto* list = box(Size::xs);
        const bool busy = history_.busy;
        for (const auto& r : history_.rows) {
            auto* row = row_button(qs(r.title), format_age(r.modified), false, busy ? Callback{} : Callback([this, r] { open_history(r); }));
            row->setAccessibleName(qs(r.title));
            if (history_.confirm == r.id) {
                lay(list)->addWidget(row);
                lay(list)->addWidget(bar({label(QStringLiteral("Delete this terminal conversation?"), "caption", "danger")},
                                         {button(QStringLiteral("Cancel"), "ghost", [this] { history_.confirm.reset(), refresh_history(); }),
                                          button(QStringLiteral("Delete"), "danger",
                                                 busy ? Callback{} : Callback([this, r] { delete_history(r); }))}));
                continue;
            }
            lay(list)->addWidget(bar({row}, {button(QStringLiteral("Delete"), "ghost", busy ? Callback{} : Callback([this, id = r.id] {
                                                 history_.confirm = id;
                                                 refresh_history();
                                             }))}));
        }
        content = card(list);
    }
    lay(history_box_)->addWidget(section(QStringLiteral("OMP terminal history"),
                                         QStringLiteral("Open a terminal conversation to import it into this project."), {content}));
}

void Projects::open_history(const Row& row) {
    if (history_.busy || !history_.folder || changing_.contains(project_)) return;
    history_.busy = true;
    refresh_history();
    async(this, [lib = wb_.services.library, s = service_, owner = wb_.services.node_key, p = project_, dir = *history_.folder, row] {
        return import_row(*lib, *s, owner, p, dir, row);
    }, [this, scan = history_.scan](std::expected<std::string, std::string> r) {
        history_.busy = false;
        if (!r) notify(QStringLiteral("Can't open OMP terminal session: ") + qs(r.error()));
        else if (scan == history_.scan && wb_.window->screen() == SCREEN) {
            wb_.window->close_screen();
            if (auto o = wb_.runtime.open(SessionId(*r)); !o) report(u"Can't open the session", o.error());
        }
        refresh_list();
        scan_history(history_.folder);
    });
}

void Projects::delete_history(const Row& row) {
    history_.confirm.reset();
    if (history_.busy || !history_.folder || !wb_.services.models) return;
    history_.busy = true;
    refresh_history();
    async(this, [m = wb_.services.models, d = *history_.folder, id = row.id] { return erase(m, d, id); }, [this](std::expected<void, std::string> r) {
        history_.busy = false;
        if (!r) notify(QStringLiteral("Can't delete OMP terminal session: ") + qs(r.error()));
        scan_history(history_.folder);
    });
}

// ---- New project ----------------------------------------------------------------------------------

void Projects::create() {
    creating_ = true;
    build_form();
    wb_.window->show_screen(FORM_SCREEN, this);
    form_name_->setFocus();
}

void Projects::build_form() {
    instructions_ = nullptr;
    actions_ = history_box_ = nullptr;
    auto* page = new QWidget;
    column(page, Size::l, Size::l);
    form_name_ = new QLineEdit;
    form_name_->setPlaceholderText(QStringLiteral("Launch plan"));
    form_folder_ = new QLineEdit(QString::fromStdString(wb_.runtime.cwd().string()));
    form_folder_->setPlaceholderText(QStringLiteral("/path/to/folder"));
    form_folder_->setCursorPosition(0); // show the start of the path
    form_instructions_ = editor(QStringLiteral("Conventions, constraints, where things live…"));
    form_error_ = label({}, "caption", "danger");
    form_error_->hide();
    auto* choose = button(QStringLiteral("Choose…"), "secondary", [this] {
        auto d = QFileDialog::getExistingDirectory(this, QStringLiteral("Project folder"), form_folder_->text().trimmed());
        if (!d.isEmpty()) form_folder_->setText(d), form_folder_->setCursorPosition(0), form_error_->hide();
    });
    form_create_ = button(QStringLiteral("Create project"), "primary", [this] { submit_form(); });
    auto update = [this] { form_create_->setEnabled(!form_name_->text().trimmed().isEmpty() && !form_folder_->text().trimmed().isEmpty()); };
    connect(form_name_, &QLineEdit::textChanged, this, update);
    connect(form_folder_, &QLineEdit::textChanged, this, update);
    connect(form_name_, &QLineEdit::returnPressed, this, [this] { if (form_create_->isEnabled()) submit_form(); });
    update();
    auto* cancel = button(QStringLiteral("Cancel"), "ghost", [this] {
        creating_ = false;
        // Back to the project screen it was opened over, if any.
        if (!project_.empty()) open(project_);
        else wb_.window->close_screen();
    });
    for (auto* w : {static_cast<QWidget*>(label(QStringLiteral("New project"), "title")),
                    section(QStringLiteral("Name"), {}, {form_name_}),
                    section(QStringLiteral("Folder"),
                            QStringLiteral("New chats in this project start here. Its .omgui folder links to every folder the project's chats run in."),
                            {bar({form_folder_}, {choose})}),
                    section(QStringLiteral("Shared instructions"),
                            QStringLiteral("Optional. Given to every chat in this project, like a CLAUDE.md for the whole project."),
                            {form_instructions_}),
                    bar({form_error_}, {cancel, form_create_})})
        page->layout()->addWidget(w);
    static_cast<QVBoxLayout*>(page->layout())->addStretch(1);
    // The page takes the pane's width: no child's minimum may widen it past the viewport.
    page->layout()->setSizeConstraint(QLayout::SetNoConstraint);
    page->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    set_content(page);
}

void Projects::submit_form() {
    const auto name = trimmed(form_name_->text());
    lp::ProjectSettings settings;
    settings.instructions = trim_end(form_instructions_->toPlainText());
    settings.folder = std::filesystem::path(trimmed(form_folder_->text()));
    if (name.empty()) return;
    auto fail = [this](const QString& e) {
        form_error_->setText(e);
        form_error_->show();
        form_create_->setText(QStringLiteral("Create project"));
        form_create_->setEnabled(true);
    };
    if (!is_dir(*settings.folder)) return fail(qs(settings.folder->string()) + QStringLiteral(" isn't a folder"));
    form_error_->hide();
    form_create_->setText(QStringLiteral("Creating…"));
    form_create_->setEnabled(false);
    async(this, [s = service_, name, settings] { return s->create(name, settings); },
          [this, name, fail](Result<std::optional<std::filesystem::path>> r) {
              if (!r) {
                  if (creating_) fail(qs(r.error().to_string()));
                  else report(QStringLiteral("Can't create project %1").arg(qs(name)), r.error());
                  return;
              }
              async(this, [s = service_] { return s->projects(); }, [this, name](Result<std::vector<lp::ProjectSummary>> l) {
                  if (l) list_ = std::move(*l);
                  refresh_list();
                  open(name);
              });
          });
}

} // namespace loa::ui
