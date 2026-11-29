#include "settings/settings.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "kit/text.hpp"
#include "kit/theme.hpp"
#include "kit/widgets.hpp"
#include "loa/core/schema.hpp"
#include "loa/mcp/server.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/settings/models.hpp"
#include "loa/settings/settings.hpp"
#include "loa/updater/updater.hpp"
#include "settings/update_gates.hpp"
#include "session/composer.hpp"
#include "session/runtime.hpp"

namespace loa::ui {

namespace {

namespace fs = std::filesystem;
namespace omp = settings::omp;
namespace up = updater;
using contracts::AvailabilityStatus;

constexpr std::string_view OMP = "omp";
constexpr std::string_view APP_VERSION = "0.1.0";
constexpr std::string_view MODEL_DEFAULT = "(omp default)", THINKING_DEFAULT = "(default)";
constexpr std::size_t DETAIL_LINES = 12, NOTE_LINES = 16;

QString q(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }
std::string str(const QString& s) { return s.trimmed().toStdString(); }

std::string join(const std::vector<std::string>& v, std::string_view sep = ", ") {
    std::string out;
    for (const auto& s : v) out += (out.empty() ? "" : std::string(sep)) + s;
    return out;
}

// A comma separated list, trimmed, blanks dropped.
std::vector<std::string> split(const QString& text) {
    std::vector<std::string> out;
    for (const auto& part : text.split(QLatin1Char(',')))
        if (!part.trimmed().isEmpty()) out.push_back(str(part));
    return out;
}

QStringList qlist(const std::vector<std::string>& v) {
    QStringList out;
    for (const auto& s : v) out << q(s);
    return out;
}

std::vector<std::string> slist(const QStringList& v) {
    std::vector<std::string> out;
    for (const auto& s : v) out.push_back(str(s));
    return out;
}

// The first non-blank line, trimmed.
QString first_line(std::string_view text) {
    for (const auto& line : q(text).split(QLatin1Char('\n')))
        if (!line.trimmed().isEmpty()) return line.trimmed();
    return {};
}

// A column without margins.
QVBoxLayout* flush(QWidget* w, Size spacing = Size::s) {
    auto* box = column(w, Size::s, spacing);
    box->setContentsMargins(0, 0, 0, 0);
    return box;
}

// `widgets` side by side; a null one is a stretch.
QWidget* hrow(std::initializer_list<QWidget*> widgets) {
    auto* w = new QWidget;
    auto* box = new QHBoxLayout(w);
    box->setContentsMargins(0, 0, 0, 0);
    box->setSpacing(theme().size(Size::s));
    for (auto* each : widgets)
        if (each) box->addWidget(each);
        else box->addStretch(1);
    return w;
}

QLabel* note(const QString& text, const char* tone = "muted") {
    auto* l = label(text, "label", tone);
    l->setWordWrap(true);
    return l;
}

QLineEdit* line(const QString& text, const QString& placeholder, std::function<void(const QString&)> edited) {
    auto* e = new QLineEdit(text);
    e->setPlaceholderText(placeholder);
    if (edited) QObject::connect(e, &QLineEdit::textEdited, e, std::move(edited));
    return e;
}

QPlainTextEdit* editor(const QString& text, std::function<void(const QString&)> edited) {
    auto* e = new QPlainTextEdit(text);
    e->setMinimumHeight(theme().size(Size::list_width) / 2);
    if (edited) QObject::connect(e, &QPlainTextEdit::textChanged, e, [e, edited = std::move(edited)] { edited(e->toPlainText()); });
    return e;
}

bool confirm(QWidget* parent, const QString& title, const QString& question) {
    return QMessageBox::question(parent, title, question) == QMessageBox::Yes;
}

// The harness the shown (else the next) session runs on.
std::optional<std::string> current_harness(const Workbench& wb) {
    if (const auto* s = wb.runtime.active())
        if (auto id = s->harness_id()) return std::string(*id);
    return wb.runtime.next_harness();
}
bool omp_active(const Workbench& wb) { return current_harness(wb) == OMP; }

// A page that shows `body` or, while omp isn't the harness in use, an empty state.
struct OmpGate {
    QStackedWidget* stack = nullptr;
    static OmpGate make(QWidget* owner, QWidget* body, const QString& what) {
        auto* stack = new QStackedWidget;
        stack->addWidget(empty_state(Icon::Bot, QStringLiteral("Available with omp sessions"),
                                     QStringLiteral("Switch to omp in Harnesses to edit %1.").arg(what)));
        stack->addWidget(body);
        flush(owner)->addWidget(stack);
        return {stack};
    }
    // Shows the body when omp is in use.
    bool update(const Workbench& wb) const {
        const bool on = omp_active(wb);
        stack->setCurrentIndex(on ? 1 : 0);
        return on;
    }
};

// ---- general -------------------------------------------------------------------------------

class GeneralSection : public QWidget {
  public:
    explicit GeneralSection(Workbench& wb);
    void load();
    void set_theme(const QString& name);
    void commands();

  private:
    void apply_theme();
    Workbench& wb_;
    QComboBox* theme_;
    QPlainTextEdit* overrides_;
    QLabel* problems_;
    QCheckBox *tabs_, *video_;
    QComboBox* capture_;
};

GeneralSection::GeneralSection(Workbench& wb) : wb_(wb) {
    auto* box = column(this, Size::m, Size::m);
    box->addWidget(section_header(QStringLiteral("Appearance")));
    theme_ = new QComboBox;
    for (auto name : theme_names()) theme_->addItem(q(name));
    theme_->setToolTip(QStringLiteral("A built-in theme, or a theme file set in the config"));
    overrides_ = new QPlainTextEdit;
    overrides_->setPlaceholderText(QStringLiteral("Overrides, one per line: color.<role>, size.<role> or alpha.<name> = value"));
    overrides_->setMinimumHeight(theme().size(Size::list_width) / 2);
    problems_ = note({}, "danger");
    auto* form = new QFormLayout;
    form->addRow(QStringLiteral("Theme"), theme_);
    form->addRow(QStringLiteral("Overrides"), overrides_);
    box->addLayout(form);
    box->addWidget(problems_);
    box->addWidget(hrow({nullptr, button(QStringLiteral("Apply"), "primary", [this] { apply_theme(); })}));
    QObject::connect(theme_, &QComboBox::activated, this, [this] { apply_theme(); });

    box->addWidget(section_header(QStringLiteral("Window")));
    tabs_ = new QCheckBox(QStringLiteral("Show open projects as tabs"));
    QObject::connect(tabs_, &QCheckBox::toggled, this, [this](bool on) {
        if (wb_.window) wb_.window->set_project_tabs(on);
        wb_.services.edit_config("settings", [&](auto& c) { c.project_tabs = on; });
    });
    box->addWidget(tabs_);

    box->addWidget(section_header(QStringLiteral("Surfaces")));
    video_ = new QCheckBox(QStringLiteral("Stream surfaces as video"));
    QObject::connect(video_, &QCheckBox::toggled, this,
                     [this](bool on) { wb_.services.edit_config("surface settings", [&](auto& c) { c.surfaces.video = on; }); });
    capture_ = new QComboBox;
    capture_->addItem(QStringLiteral("Headless screencast"), 0);
    capture_->addItem(QStringLiteral("Virtual display"), 1);
    QObject::connect(capture_, &QComboBox::activated, this, [this](int i) {
        wb_.services.edit_config("surface settings",
                                 [&](auto& c) { c.surfaces.browser_capture = static_cast<settings::BrowserCapture>(i); });
    });
    box->addWidget(video_);
    auto* surfaces = new QFormLayout;
    surfaces->addRow(QStringLiteral("Browser capture"), capture_);
    box->addLayout(surfaces);
    box->addStretch(1);
    load();
}

void GeneralSection::load() {
    const auto config = wb_.services.read_config();
    const QSignalBlocker a(tabs_), b(video_), c(capture_);
    const auto theme = q(config.appearance.theme);
    if (!theme.isEmpty() && theme_->findText(theme) < 0) theme_->addItem(theme); // a theme file path
    theme_->setCurrentText(theme);
    overrides_->setPlainText(q(config.appearance.overrides));
    tabs_->setChecked(config.project_tabs);
    video_->setChecked(config.surfaces.video);
    capture_->setCurrentIndex(static_cast<int>(config.surfaces.browser_capture));
}

void GeneralSection::apply_theme() {
    settings::Appearance appearance{str(theme_->currentText()), overrides_->toPlainText().toStdString()};
    if (appearance.theme.empty()) appearance.theme = "system";
    auto [loaded, problems] = load_theme(appearance, desktop_dark().value_or(true));
    problems_->setText(qlist(problems).join(QLatin1Char('\n')));
    problems_->setVisible(!problems.empty());
    apply(*qobject_cast<QApplication*>(QCoreApplication::instance()), std::move(loaded));
    wb_.services.edit_config("theme", [&](auto& c) { c.appearance = appearance; });
}

void GeneralSection::set_theme(const QString& name) {
    theme_->setCurrentText(name);
    apply_theme();
}

void GeneralSection::commands() {
    wb_.commands.add({.id = "theme.", .section = "Theme", .each = [this] {
        std::vector<Command> out;
        for (auto name : theme_names()) {
            const QString n = q(name);
            out.push_back({.id = "theme." + n, .title = "Theme: " + n, .section = "Theme",
                           .run = [this, n](const QString&) { set_theme(n); }});
        }
        return out;
    }});
}

// ---- agents --------------------------------------------------------------------------------

struct AgentData {
    fs::path agent_dir;
    omp::AgentList list;
    std::vector<std::string> tools, models;
    std::optional<std::string> tools_note;
};

// omp's `provider/model` ids after its role aliases (`@default`); empty when the catalog can't be read.
// Blocks.
std::vector<std::string> model_choices(models::Service& service) {
    auto catalog = service.catalog();
    std::vector<std::string> out;
    if (!catalog) return out;
    std::set<std::string> roles, ids;
    for (const auto& r : catalog->roles) roles.insert("@" + r.role);
    for (const auto& m : catalog->models) ids.insert(m.model.selector());
    out.assign(roles.begin(), roles.end());
    out.insert(out.end(), ids.begin(), ids.end());
    return out;
}

// Blocks: starts omp through the bridge to read its tool names.
std::expected<AgentData, std::string> read_agents(models::Service& service, const fs::path& project, mcp::bridge::OmpBridgeConfig bridge) {
    auto files = service.files();
    if (!files) return std::unexpected("Can't find omp's agent directory: " + files.error().to_string());
    AgentData d{files->agent_dir, omp::list_agents(files->agent_dir, project), {}, {}, {}};
    auto executor = mcp::bridge::OmpExecutor::start(std::move(bridge));
    std::vector<contracts::ToolSpec> specs;
    if (executor) specs = (*executor)->tools();
    if (!specs.empty()) {
        for (auto& spec : specs) d.tools.push_back(std::move(spec.name));
    } else {
        d.tools.assign(mcp::bridge::DEFAULT_TOOLS.begin(), mcp::bridge::DEFAULT_TOOLS.end());
        d.tools_note = "Showing omp's default tools: " + (executor ? std::string("omp reported no tools") : executor.error().to_string());
    }
    d.models = model_choices(service);
    return d;
}

// Checkable rows: `offered`, then `on` entries not offered; `on` ones checked.
void set_checks(QListWidget* list, const std::vector<std::string>& offered, const std::vector<std::string>& on) {
    list->clear();
    auto add = [&](const std::string& name) {
        auto* item = new QListWidgetItem(q(name), list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(std::ranges::find(on, name) != on.end() ? Qt::Checked : Qt::Unchecked);
    };
    for (const auto& name : offered) add(name);
    for (const auto& name : on)
        if (std::ranges::find(offered, name) == offered.end()) add(name);
}

// The checked rows in order; none leaves the key out (omp's default).
std::optional<std::vector<std::string>> checked(const QListWidget* list) {
    std::vector<std::string> out;
    for (int i = 0; i < list->count(); ++i)
        if (list->item(i)->checkState() == Qt::Checked) out.push_back(list->item(i)->text().toStdString());
    if (out.empty()) return std::nullopt;
    return out;
}

class AgentsSection : public QWidget {
  public:
    explicit AgentsSection(Workbench& wb);
    // Lists the agents; `then` runs once they are in.
    void load(std::function<void()> then = {});
    void commands(SettingsHost& host);

  private:
    QWidget* build_form();
    void relist();
    void fill(const omp::AgentFile* file, bool copy);
    void select(const fs::path& path);
    [[nodiscard]] Result<omp::Agent> build() const;
    bool check(const omp::Agent& agent);
    void save();
    void toggle();
    void remove();
    [[nodiscard]] Result<fs::path> overwrite(const omp::Agent& agent, const fs::path& path) const;
    void saved(const std::string& name, const Result<fs::path>& path, const char* verb);
    void show_error(const QString& message);
    [[nodiscard]] const omp::AgentFile* file(const fs::path& path) const;

    Workbench& wb_;
    OmpGate gate_;
    std::optional<fs::path> agent_dir_;
    std::vector<omp::AgentFile> files_;
    std::vector<std::string> tools_, models_;
    std::optional<omp::Agent> base_;
    std::optional<fs::path> editing_;
    bool show_errors_ = false;
    QListWidget* list_ = nullptr;
    QComboBox *template_ = nullptr, *model_ = nullptr, *thinking_ = nullptr;
    QLineEdit *name_ = nullptr, *description_ = nullptr;
    QListWidget *tools_list_ = nullptr, *spawns_list_ = nullptr;
    QPlainTextEdit* body_ = nullptr;
    QLabel *errors_ = nullptr, *note_ = nullptr;
    QPushButton *toggle_ = nullptr, *delete_ = nullptr;
};

AgentsSection::AgentsSection(Workbench& wb) : wb_(wb) { gate_ = OmpGate::make(this, build_form(), QStringLiteral("agents")); }

QWidget* AgentsSection::build_form() {
    auto* body = new QWidget;
    auto* row = new QHBoxLayout(body);
    list_ = new QListWidget;
    list_->setFixedWidth(theme().size(Size::list_width));
    QObject::connect(list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        const auto i = static_cast<std::size_t>(list_->row(item));
        if (i < files_.size()) fill(&files_[i], false);
    });
    auto* left = new QWidget;
    auto* lbox = flush(left);
    lbox->addWidget(button(QStringLiteral("New agent"), "secondary", [this] { fill(nullptr, false); }));
    lbox->addWidget(list_, 1);
    row->addWidget(left);

    auto* form_w = new QWidget;
    auto* box = column(form_w, Size::m, Size::s);
    template_ = new QComboBox;
    QObject::connect(template_, &QComboBox::activated, this, [this](int i) {
        if (i == 0) fill(nullptr, false);
        else if (static_cast<std::size_t>(i - 1) < files_.size()) fill(&files_[static_cast<std::size_t>(i - 1)], true);
    });
    auto changed = [this](const QString&) {
        if (show_errors_)
            if (auto a = build()) check(*a);
    };
    name_ = line({}, QStringLiteral("reviewer"), changed);
    description_ = line({}, QStringLiteral("What it does and when to use it"), changed);
    model_ = new QComboBox;
    model_->setEditable(true);
    model_->setToolTip(QStringLiteral("A model, a role (@slow) or a comma separated fallback chain"));
    thinking_ = new QComboBox;
    thinking_->addItem(q(THINKING_DEFAULT));
    for (auto level : omp::THINKING_LEVELS) thinking_->addItem(q(level));
    tools_list_ = new QListWidget;
    spawns_list_ = new QListWidget;
    body_ = editor({}, {});
    errors_ = note({}, "danger");
    note_ = note({});
    auto* form = new QFormLayout;
    form->addRow(QStringLiteral("Start from"), template_);
    form->addRow(QStringLiteral("Name"), name_);
    form->addRow(QStringLiteral("Description"), description_);
    form->addRow(QStringLiteral("Model"), model_);
    form->addRow(QStringLiteral("Thinking"), thinking_);
    form->addRow(QStringLiteral("Tools"), tools_list_);
    form->addRow(QString(), note_);
    form->addRow(QStringLiteral("May spawn"), spawns_list_);
    form->addRow(QStringLiteral("Prompt"), body_);
    box->addLayout(form);
    box->addWidget(errors_);
    toggle_ = button(QStringLiteral("Disable"), "ghost", [this] { toggle(); });
    delete_ = button(QStringLiteral("Delete"), "danger", [this] { remove(); });
    box->addWidget(hrow({button(QStringLiteral("Save"), "primary", [this] { save(); }), toggle_, delete_, nullptr}));
    box->addStretch(1);
    row->addWidget(scroller(form_w), 1);
    return body;
}

void AgentsSection::load(std::function<void()> then) {
    if (!gate_.update(wb_)) return;
    const auto* harness = wb_.runtime.harness(OMP);
    auto bridge = mcp::bridge::OmpBridgeConfig::make(wb_.runtime.cwd(), wb_.services.data / "omp-bridge" / "tools");
    if (harness && harness->executable) bridge.program = *harness->executable;
    async(this, [service = wb_.services.models, project = wb_.runtime.cwd(), bridge = std::move(bridge)] { return read_agents(*service, project, bridge); },
          [this, then = std::move(then)](std::expected<AgentData, std::string> data) {
              if (!data) return notify(q(data.error()));
              agent_dir_ = std::move(data->agent_dir);
              files_ = std::move(data->list.files);
              tools_ = std::move(data->tools);
              models_ = std::move(data->models);
              note_->setText(q(data->tools_note.value_or("")));
              note_->setVisible(data->tools_note.has_value());
              QStringList broken;
              for (const auto& [path, error] : data->list.broken) broken << q(path.string() + ": " + error.to_string());
              if (!broken.isEmpty()) notify(QStringLiteral("Some agent files can't be read: ") + broken.join(QStringLiteral("; ")));
              relist();
              if (editing_) select(*editing_);
              else if (name_->text().isEmpty()) fill(nullptr, false);
              if (then) then();
          });
}

void AgentsSection::relist() {
    list_->clear();
    template_->clear();
    template_->addItem(QStringLiteral("Blank"));
    for (const auto& f : files_) {
        QString text = q(f.agent.name());
        if (f.project) text += QStringLiteral(" · project");
        if (!f.enabled) text += QStringLiteral(" (disabled)");
        auto* item = new QListWidgetItem(text, list_);
        item->setToolTip(q(f.path.string()));
        template_->addItem(QStringLiteral("Copy of ") + q(f.agent.name()));
    }
    model_->clear();
    model_->addItem(q(MODEL_DEFAULT));
    for (const auto& m : models_) model_->addItem(q(m));
}

const omp::AgentFile* AgentsSection::file(const fs::path& path) const {
    auto it = std::ranges::find_if(files_, [&](const omp::AgentFile& f) { return f.path == path; });
    return it == files_.end() ? nullptr : &*it;
}

void AgentsSection::fill(const omp::AgentFile* f, bool copy) {
    const omp::Agent* a = f ? &f->agent : nullptr;
    base_ = a ? std::optional(*a) : std::nullopt;
    editing_ = f && !copy ? std::optional(f->path) : std::nullopt;
    show_errors_ = false;
    errors_->clear();
    errors_->hide();
    template_->setCurrentIndex(copy && f ? static_cast<int>(f - files_.data()) + 1 : 0);
    name_->setText(a ? q(a->name() + (copy ? "-copy" : "")) : QString());
    description_->setText(a ? q(a->description()) : QString());
    const auto model = a ? a->model() : std::nullopt;
    model_->setCurrentText(model ? q(join(*model)) : q(MODEL_DEFAULT));
    const auto thinking = a ? a->thinking_level() : std::nullopt;
    thinking_->setCurrentText(q(thinking.value_or(std::string(THINKING_DEFAULT))));
    set_checks(tools_list_, tools_, a ? a->tools().value_or(std::vector<std::string>{}) : std::vector<std::string>{});
    std::vector<std::string> others;
    for (const auto& other : files_)
        if (other.agent.name() != str(name_->text()) && std::ranges::find(others, other.agent.name()) == others.end())
            others.push_back(other.agent.name());
    set_checks(spawns_list_, others, a ? a->spawns().value_or(std::vector<std::string>{}) : std::vector<std::string>{});
    body_->setPlainText(a ? q(a->body()) : QString());
    toggle_->setEnabled(editing_.has_value());
    delete_->setEnabled(editing_.has_value());
    toggle_->setText(f && !f->enabled ? QStringLiteral("Enable") : QStringLiteral("Disable"));
}

void AgentsSection::select(const fs::path& path) {
    if (const auto* f = file(path)) fill(f, false);
}

Result<omp::Agent> AgentsSection::build() const {
    auto agent = base_ ? Result<omp::Agent>(*base_) : omp::Agent::create("", "");
    if (!agent) return agent;
    Result<> r;
    auto set = [&](std::string_view key, std::optional<std::vector<std::string>> now, std::optional<std::vector<std::string>> before) {
        if (r && now != before) r = agent->set(key, std::move(now));
    };
    if (const auto name = str(name_->text()); name != agent->name()) r = agent->set("name", name);
    if (const auto d = str(description_->text()); r && d != agent->description()) r = agent->set("description", d);
    const auto model_text = model_->currentText().trimmed();
    set("model", model_text == q(MODEL_DEFAULT) || model_text.isEmpty() ? std::nullopt : std::optional(split(model_text)),
        agent->model());
    std::optional<std::string> thinking;
    if (thinking_->currentText() != q(THINKING_DEFAULT)) thinking = str(thinking_->currentText());
    if (r && thinking != agent->thinking_level())
        r = thinking ? agent->set("thinkingLevel", *thinking) : agent->set("thinkingLevel", std::optional<std::vector<std::string>>{});
    set("tools", checked(tools_list_), agent->tools());
    set("spawns", checked(spawns_list_), agent->spawns());
    if (!r) return std::unexpected(std::move(r.error()));
    if (const auto body = body_->toPlainText().toStdString(); body != agent->body()) agent->set_body(body);
    return agent;
}

bool AgentsSection::check(const omp::Agent& agent) {
    std::vector<std::string> known;
    for (const auto& f : files_) known.push_back(f.agent.name());
    QStringList lines;
    for (const auto& e : omp::validate_agent(agent, tools_, known)) lines << q(e.field + ": " + e.message);
    errors_->setText(lines.join(QLatin1Char('\n')));
    errors_->setVisible(!lines.isEmpty());
    return lines.isEmpty();
}

void AgentsSection::show_error(const QString& message) {
    errors_->setText(message);
    errors_->show();
}

Result<fs::path> AgentsSection::overwrite(const omp::Agent& agent, const fs::path& path) const {
    const fs::path dir = path.has_parent_path() ? path.parent_path() : *agent_dir_ / "agents";
    const auto* f = file(path);
    const bool enabled = !f || f->enabled;
    auto written = omp::write_agent(dir, agent, true);
    if (!written) return written;
    if (fs::exists(path) && path != *written)
        if (auto removed = omp::remove_agent(path); !removed) return std::unexpected(std::move(removed.error()));
    if (enabled) return written;
    return omp::set_agent_enabled(*written, false);
}

void AgentsSection::save() {
    show_errors_ = true;
    if (!agent_dir_) return show_error(QStringLiteral("omp's agent directory isn't known yet"));
    auto agent = build();
    if (!agent) return show_error(q(agent.error().to_string()));
    if (!check(*agent)) return;
    const auto name = agent->name();
    auto clash = std::ranges::find_if(files_, [&](const omp::AgentFile& f) {
        return f.agent.name() == name && (!editing_ || f.path != *editing_);
    });
    if (clash != files_.end()) {
        if (!confirm(this, QStringLiteral("Replace agent"), QStringLiteral("Replace %1?").arg(q(name)))) return;
        const fs::path path = clash->path;
        auto written = overwrite(*agent, path);
        // Renaming onto another agent: the renamed file goes.
        if (written && editing_ && *editing_ != path && fs::exists(*editing_))
            if (auto removed = omp::remove_agent(*editing_); !removed) return show_error(q(removed.error().to_string()));
        return saved(name, written, "Saved");
    }
    if (editing_) return saved(name, overwrite(*agent, *editing_), "Saved");
    saved(name, omp::write_agent(*agent_dir_ / "agents", *agent, false), "Saved");
}

void AgentsSection::saved(const std::string& name, const Result<fs::path>& path, const char* verb) {
    if (!path) return show_error(q(path.error().to_string()));
    notify(QStringLiteral("%1 %2. omp sessions started from now on pick up the change; sessions already running won't.")
               .arg(QLatin1String(verb), q(name)));
    files_ = omp::list_agents(*agent_dir_, wb_.runtime.cwd()).files;
    relist();
    select(*path);
}

void AgentsSection::toggle() {
    const auto* f = editing_ ? file(*editing_) : nullptr;
    if (!f) return;
    const bool enabled = f->enabled;
    saved(f->agent.name(), omp::set_agent_enabled(f->path, !enabled), enabled ? "Disabled" : "Enabled");
}

void AgentsSection::remove() {
    const auto* f = editing_ ? file(*editing_) : nullptr;
    if (!f || !confirm(this, QStringLiteral("Delete agent"), QStringLiteral("Delete %1?").arg(q(f->agent.name())))) return;
    const auto name = f->agent.name();
    if (auto removed = omp::remove_agent(f->path); !removed) return show_error(q(removed.error().to_string()));
    notify_ok(QStringLiteral("Deleted %1. omp sessions started from now on won't have it; sessions already running keep it.").arg(q(name)));
    files_ = omp::list_agents(*agent_dir_, wb_.runtime.cwd()).files;
    relist();
    fill(nullptr, false);
}

void AgentsSection::commands(SettingsHost& host) {
    auto when = [this] { return omp_active(wb_); };
    wb_.commands.add({.id = "agents.new", .title = "New agent", .section = "Agents", .when = when, .run = [this, &host](const QString&) {
                          host.open(QStringLiteral("agents"));
                          fill(nullptr, false);
                      }});
    wb_.commands.add({.id = "agents.edit.", .section = "Agents", .when = when, .each = [this, &host] {
        std::vector<Command> out;
        std::set<std::string> seen;
        for (const auto& f : files_) {
            const auto name = f.agent.name();
            if (!seen.insert(name).second) continue;
            out.push_back({.id = "agents.edit." + q(name), .title = "Edit agent: " + q(name), .section = "Agents",
                           .run = [this, &host, path = f.path](const QString&) {
                               editing_ = path;
                               host.open(QStringLiteral("agents"));
                           }});
        }
        return out;
    }});
}

// ---- workflows -----------------------------------------------------------------------------

struct WorkflowData {
    std::vector<omp::Workflow> workflows;
    omp::WorkflowSnapshot snapshot;
    std::vector<std::pair<std::string, bool>> agents; // name, enabled
};

// Blocks.
std::expected<WorkflowData, std::string> read_workflows(models::Service& service, const fs::path& project) {
    auto files = service.files();
    if (!files) return std::unexpected(files.error().to_string());
    auto loaded = service.load_workflows();
    if (!loaded) return std::unexpected(loaded.error().to_string());
    WorkflowData d{std::move(loaded->first), std::move(loaded->second), {}};
    for (const auto& f : omp::list_agents(files->agent_dir, project).files) d.agents.emplace_back(f.agent.name(), f.enabled);
    return d;
}

enum class Access : std::uint8_t { Allow, Disallow, Unspecified };

class WorkflowsSection : public QWidget {
  public:
    explicit WorkflowsSection(Workbench& wb);
    void load(std::function<void()> then = {});
    void commands(SettingsHost& host);
    void edit(const std::optional<std::string>& role);

  private:
    void relist();
    void render();
    void managed(QVBoxLayout* box);
    void agent_rows(QVBoxLayout* box);
    void blocks(QVBoxLayout* box);
    void save();
    void remove();
    void finished(const Result<>& result, std::optional<std::string> role);
    void set_error(const QString& message);
    void sync_picker();
    [[nodiscard]] std::optional<std::string> shown_role() const;

    Workbench& wb_;
    OmpGate gate_;
    bool busy_ = false;
    std::vector<omp::Workflow> workflows_;
    std::optional<omp::WorkflowSnapshot> snapshot_;
    std::vector<std::pair<std::string, bool>> agents_;
    std::optional<std::string> previous_, picked_;
    omp::Workflow draft_;
    QString models_text_, error_;
    QListWidget* list_ = nullptr;
    QVBoxLayout* form_ = nullptr;
};

WorkflowsSection::WorkflowsSection(Workbench& wb) : wb_(wb) {
    gate_ = OmpGate::make(this, [this] {
          auto* body = new QWidget;
          auto* row = new QHBoxLayout(body);
          list_ = new QListWidget;
          list_->setFixedWidth(theme().size(Size::list_width));
          QObject::connect(list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
              const auto i = static_cast<std::size_t>(list_->row(item));
              if (i < workflows_.size()) edit(workflows_[i].role);
          });
          auto* left = new QWidget;
          auto* lbox = flush(left);
          lbox->addWidget(button(QStringLiteral("New workflow"), "secondary", [this] { edit(std::nullopt); }));
          lbox->addWidget(list_, 1);
          row->addWidget(left);
          auto* form = new QWidget;
          form_ = column(form, Size::m, Size::s);
          row->addWidget(scroller(form), 1);
          return body;
      }(), QStringLiteral("workflows"));
    QObject::connect(&wb.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent&) { sync_picker(); });
    QObject::connect(&wb.runtime, &SessionRuntime::harnessesChanged, this, [this] { sync_picker(); });
    wb.runtime.contribute.push_back([this](contracts::SessionConfig& config, const Target& target) {
        if (target.harness != OMP) return;
        if (picked_ && !target.resume) config.model_role = picked_;
        auto role = config.model_role;
        // A resumed session keeps the role its `<session>` records.
        if (!role && target.resume)
            if (const auto* s = wb_.runtime.get(config.session_id); s && s->dom.root())
                if (auto r = s->dom.root()->str_attr(core::attr::MODEL_ROLE)) role = std::string(*r);
        if (role) config.instructions = "The active model role is `" + *role + "`. Follow the RULES.md section for that role.";
    });
}

void WorkflowsSection::load(std::function<void()> then) {
    if (!omp_active(wb_) || busy_) return;
    busy_ = true;
    async(this, [service = wb_.services.models, project = wb_.runtime.cwd()] { return read_workflows(*service, project); },
          [this, then = std::move(then)](std::expected<WorkflowData, std::string> data) {
              busy_ = false;
              if (!data) return set_error(q(data.error()));
              workflows_ = std::move(data->workflows);
              snapshot_ = std::move(data->snapshot);
              agents_ = std::move(data->agents);
              error_.clear();
              relist();
              sync_picker();
              if (then) then();
              else edit(previous_);
          });
}

void WorkflowsSection::relist() {
    list_->clear();
    for (const auto& w : workflows_) {
        std::vector<std::string> models;
        for (const auto& s : w.models) models.push_back(s.to_string());
        QString preview;
        switch (w.rules.kind) {
        case omp::Rules::Kind::None: preview = QStringLiteral("No rules in RULES.md for this role"); break;
        case omp::Rules::Kind::Managed: preview = q(w.rules.name) + QStringLiteral(" · ") + first_line(w.rules.description); break;
        default: preview = first_line(w.rules.text); break;
        }
        auto* item = new QListWidgetItem(q(w.role), list_);
        item->setToolTip(q(join(models)) + QStringLiteral("\n") + preview);
        item->setSelected(previous_ == w.role);
    }
}

void WorkflowsSection::edit(const std::optional<std::string>& role) {
    auto it = role ? std::ranges::find_if(workflows_, [&](const omp::Workflow& w) { return w.role == *role; }) : workflows_.end();
    if (role && it == workflows_.end() && !workflows_.empty()) notify(QStringLiteral("No workflow ") + q(*role));
    previous_ = it == workflows_.end() ? std::nullopt : role;
    draft_ = it == workflows_.end() ? omp::Workflow{.role = {}, .models = {}, .rules = {.kind = omp::Rules::Kind::Managed}} : *it;
    std::vector<std::string> models;
    for (const auto& s : draft_.models) models.push_back(s.to_string());
    models_text_ = q(join(models));
    render();
}

void WorkflowsSection::set_error(const QString& message) {
    error_ = message;
    render();
}

void WorkflowsSection::render() {
    clear(form_);
    if (!error_.isEmpty()) {
        form_->addWidget(note(error_, "danger"));
        form_->addWidget(hrow({button(QStringLiteral("Reload"), "secondary", [this] { load(); }), nullptr}));
    }
    auto* fields = new QFormLayout;
    auto* role = line(q(draft_.role), QStringLiteral("ROLE"), [this](const QString& v) { draft_.role = str(v); });
    role->setEnabled(draft_.rules.kind != omp::Rules::Kind::External);
    fields->addRow(QStringLiteral("Role"), role);
    fields->addRow(QStringLiteral("Models"), line(models_text_, QStringLiteral("provider/model, …"), [this](const QString& v) { models_text_ = v; }));
    auto* copy = new QComboBox;
    copy->addItem(QStringLiteral("Copy rules from…"));
    for (const auto& w : workflows_)
        if (w.rules.kind != omp::Rules::Kind::None && w.role != draft_.role) copy->addItem(q(w.role));
    QObject::connect(copy, &QComboBox::activated, this, [this, copy](int i) {
        if (i == 0) return;
        const auto from = str(copy->itemText(i));
        for (const auto& w : workflows_)
            if (w.role == from) draft_.rules = w.rules;
        QTimer::singleShot(0, this, [this] { render(); });
    });
    fields->addRow(QString(), copy);
    form_->addLayout(fields);
    using K = omp::Rules::Kind;
    if (draft_.rules.kind == K::External)
        form_->addWidget(note(QStringLiteral("Edited outside Loa: edit the raw Markdown; this workflow can't be renamed here.")));
    if (draft_.rules.kind == K::Managed) managed(form_);
    if (draft_.rules.kind == K::None) {
        form_->addWidget(note(QStringLiteral("No rules in RULES.md for this role")));
        form_->addWidget(hrow({button(QStringLiteral("Write rules"), "secondary", [this] {
                                   draft_.rules = {.kind = K::Managed, .name = draft_.role};
                                   QTimer::singleShot(0, this, [this] { render(); });
                               }),
                               nullptr}));
    } else {
        const bool raw = draft_.rules.kind != K::Managed;
        form_->addWidget(label(raw ? QStringLiteral("Rules Markdown") : QStringLiteral("Notes"), "label", "muted"));
        form_->addWidget(editor(q(raw ? draft_.rules.text : draft_.rules.notes), [this, raw](const QString& t) {
            (raw ? draft_.rules.text : draft_.rules.notes) = t.toStdString();
        }));
    }
    auto* actions = hrow({button(QStringLiteral("Save"), "primary", [this] { save(); })});
    if (previous_) {
        actions->layout()->addWidget(button(QStringLiteral("Use in new sessions"), "secondary", [this] {
            picked_ = previous_;
            sync_picker();
        }));
        actions->layout()->addWidget(button(QStringLiteral("Delete"), "danger", [this] { remove(); }));
    }
    form_->addWidget(actions);
    form_->addStretch(1);
}

void WorkflowsSection::managed(QVBoxLayout* box) {
    auto* fields = new QFormLayout;
    fields->addRow(QStringLiteral("Name"), line(q(draft_.rules.name), QStringLiteral("Research"),
                                                [this](const QString& v) { draft_.rules.name = str(v); }));
    fields->addRow(QStringLiteral("Description"), line(q(draft_.rules.description), QStringLiteral("Short description"),
                                                       [this](const QString& v) { draft_.rules.description = str(v); }));
    box->addLayout(fields);
    agent_rows(box);
    box->addWidget(label(QStringLiteral("Steps"), "label", "muted"));
    auto* steps = new ListEditor(QStringLiteral("Add a step"));
    steps->set_items(qlist(draft_.rules.steps));
    QObject::connect(steps, &ListEditor::changed, this, [this](const QStringList& items) { draft_.rules.steps = slist(items); });
    box->addWidget(steps);
    blocks(box);
}

void WorkflowsSection::agent_rows(QVBoxLayout* box) {
    auto& rules = draft_.rules;
    auto agents = agents_;
    for (const auto* names : {&rules.allowed, &rules.disallowed})
        for (const auto& n : *names)
            if (std::ranges::none_of(agents, [&](const auto& a) { return a.first == n; })) agents.emplace_back(n, false);
    if (!agents.empty()) box->addWidget(label(QStringLiteral("Agents"), "label", "muted"));
    for (const auto& [name, enabled] : agents) {
        auto* access = new QComboBox;
        access->addItems({QStringLiteral("Allow"), QStringLiteral("Disallow"), QStringLiteral("Unspecified")});
        const bool allowed = std::ranges::find(rules.allowed, name) != rules.allowed.end();
        const bool disallowed = std::ranges::find(rules.disallowed, name) != rules.disallowed.end();
        access->setCurrentIndex(static_cast<int>(allowed ? Access::Allow : disallowed ? Access::Disallow : Access::Unspecified));
        QObject::connect(access, &QComboBox::activated, this, [this, name](int i) {
            auto& r = draft_.rules;
            std::erase(r.allowed, name);
            std::erase(r.disallowed, name);
            if (i == static_cast<int>(Access::Allow)) r.allowed.push_back(name);
            if (i == static_cast<int>(Access::Disallow)) r.disallowed.push_back(name);
            QTimer::singleShot(0, this, [this] { render(); });
        });
        box->addWidget(hrow({label(q(name) + (enabled ? QString() : QStringLiteral(" (disabled)"))), nullptr, access}));
        if (!allowed) continue;
        auto it = std::ranges::find_if(rules.routing, [&](const omp::RoutingNote& n) { return n.agent == name; });
        box->addWidget(line(it == rules.routing.end() ? QString() : q(it->note), QStringLiteral("When to use %1").arg(q(name)),
                            [this, name](const QString& v) {
                                auto& routing = draft_.rules.routing;
                                auto at = std::ranges::find_if(routing, [&](const omp::RoutingNote& n) { return n.agent == name; });
                                if (at == routing.end()) routing.push_back({name, str(v)});
                                else at->note = str(v);
                            }));
    }
}

void WorkflowsSection::blocks(QVBoxLayout* box) {
    box->addWidget(label(QStringLiteral("Rule blocks"), "label", "muted"));
    for (std::size_t i = 0; i < draft_.rules.blocks.size(); ++i) {
        auto* block = new QWidget;
        auto* col = flush(block);
        col->addWidget(hrow({line(q(draft_.rules.blocks[i].heading), QStringLiteral("Heading"),
                                  [this, i](const QString& v) { draft_.rules.blocks[i].heading = str(v); }),
                             icon_button(Icon::X, QStringLiteral("Remove block"), [this, i] {
                                 draft_.rules.blocks.erase(draft_.rules.blocks.begin() + static_cast<std::ptrdiff_t>(i));
                                 QTimer::singleShot(0, this, [this] { render(); });
                             })}));
        col->addWidget(editor(q(draft_.rules.blocks[i].text), [this, i](const QString& t) { draft_.rules.blocks[i].text = t.toStdString(); }));
        box->addWidget(card(block));
    }
    box->addWidget(hrow({button(QStringLiteral("Add block"), "secondary", [this] {
                             draft_.rules.blocks.push_back({});
                             QTimer::singleShot(0, this, [this] { render(); });
                         }),
                         nullptr}));
}

void WorkflowsSection::save() {
    if (!snapshot_ || busy_) return;
    omp::Workflow w = draft_;
    w.models.clear();
    for (const auto& text : split(models_text_)) {
        auto selector = omp::Selector::parse(text);
        if (!selector) return set_error(q(selector.error().to_string()));
        w.models.push_back(std::move(*selector));
    }
    if (!previous_ && w.role.empty() && w.rules.kind == omp::Rules::Kind::Managed) {
        auto role = omp::role_for(w.rules.name);
        if (!role) return set_error(q(role.error().to_string()));
        w.role = std::move(*role);
    }
    busy_ = true;
    auto role = w.role;
    async(this, [service = wb_.services.models, w = std::move(w), previous = previous_, snapshot = *snapshot_] {
              return service->save_workflow(w, previous ? std::optional<std::string_view>(*previous) : std::nullopt, snapshot);
          },
          [this, role = std::move(role)](Result<> r) { finished(r, role); });
}

void WorkflowsSection::remove() {
    if (!snapshot_ || !previous_ || busy_) return;
    if (!confirm(this, QStringLiteral("Delete workflow"), QStringLiteral("Delete %1?").arg(q(*previous_)))) return;
    busy_ = true;
    async(this, [service = wb_.services.models, role = *previous_, snapshot = *snapshot_] { return service->remove_workflow(role, snapshot); },
          [this](Result<> r) { finished(r, std::nullopt); });
}

void WorkflowsSection::finished(const Result<>& result, std::optional<std::string> role) {
    busy_ = false;
    if (!result) return set_error(q(result.error().to_string()));
    notify_ok(role ? QStringLiteral("Workflow saved") : QStringLiteral("Workflow deleted"));
    previous_ = std::move(role);
    load();
}

std::optional<std::string> WorkflowsSection::shown_role() const {
    if (const auto* s = wb_.runtime.active(); s && s->dom.root())
        if (auto r = s->dom.root()->str_attr(core::attr::MODEL_ROLE)) return std::string(*r);
    return picked_;
}

void WorkflowsSection::sync_picker() {
    if (!wb_.composer) return;
    PickerSpec spec{.title = QStringLiteral("Workflow")};
    if (omp_active(wb_)) {
        const auto current = shown_role();
        for (const auto& w : workflows_) {
            const bool managed = w.rules.kind == omp::Rules::Kind::Managed;
            spec.choices.push_back({q(w.role), managed && !w.rules.name.empty() ? q(w.rules.name) : q(w.role),
                                    w.rules.kind == omp::Rules::Kind::None ? QString() : first_line(w.rules.description)});
        }
        spec.current = current ? q(*current) : QString();
        spec.picked = [this](const QString& id) {
            picked_ = str(id);
            sync_picker();
        };
    }
    wb_.composer->set_picker(QStringLiteral("workflow"), std::move(spec));
}

void WorkflowsSection::commands(SettingsHost& host) {
    wb_.commands.add({.id = "workflows.new", .title = "New workflow", .section = "Workflows", .run = [this, &host](const QString&) {
                          host.open(QStringLiteral("workflows"));
                          load([this] { edit(std::nullopt); });
                      }});
    auto family = [this, &host](QString prefix, QString title, bool use) {
        return Command{.id = prefix, .section = "Workflows", .each = [this, &host, prefix, title, use] {
                           std::vector<Command> out;
                           for (const auto& w : workflows_)
                               out.push_back({.id = prefix + q(w.role), .title = title + q(w.role), .section = "Workflows",
                                              .run = [this, &host, role = w.role, use](const QString&) {
                                                  if (use && !omp_active(wb_)) return notify(QStringLiteral("Available with omp sessions"));
                                                  if (use) {
                                                      picked_ = role;
                                                      return sync_picker();
                                                  }
                                                  previous_ = role;
                                                  host.open(QStringLiteral("workflows"));
                                              }});
                           return out;
                       }};
    };
    wb_.commands.add(family(QStringLiteral("workflows.edit."), QStringLiteral("Edit workflow: "), false));
    wb_.commands.add(family(QStringLiteral("workflows.use."), QStringLiteral("Use workflow: "), true));
}

// ---- updates -------------------------------------------------------------------------------

QString version(const std::optional<up::Version>& v) { return v ? q(v->to_string()) : QStringLiteral("none"); }

std::string_view trim_v(std::string_view text) {
    if (text.starts_with('v')) text.remove_prefix(1);
    return text;
}

// Lines of `text` up to `shown`, then how many more there are.
QWidget* folded(const QString& head, const QStringList& lines, std::size_t shown) {
    auto* w = new QWidget;
    auto* col = flush(w, Size::xs);
    if (!head.isEmpty()) col->addWidget(label(head, "label"));
    const auto n = static_cast<std::size_t>(lines.size());
    for (std::size_t i = 0; i < std::min(shown, n); ++i) col->addWidget(label(lines[static_cast<qsizetype>(i)], "caption", "muted"));
    if (n > shown) col->addWidget(label(QStringLiteral("… %1 more").arg(n - shown), "caption", "muted"));
    return w;
}

QWidget* gate_report(const up::GateReport& r) {
    auto* w = new QWidget;
    auto* col = flush(w, Size::xs);
    const auto harmful = std::ranges::count_if(r.checks, [](const auto& c) { return c.verdict == up::Verdict::Harmful; });
    const QString verdict = r.checks.empty() ? QStringLiteral("No gate checks apply; the signature is checked at swap.")
                            : harmful == 0   ? QStringLiteral("All %1 checks passed.").arg(r.checks.size())
                                             : QStringLiteral("%1 of %2 checks found something harmful.").arg(harmful).arg(r.checks.size());
    col->addWidget(hrow({label(QStringLiteral("Gate report %1 → %2").arg(q(r.from.to_string()), q(r.to.to_string())), "label"),
                         label(verdict, "label", harmful == 0 ? "ok" : "danger"), nullptr}));
    for (const auto& c : r.checks) {
        const bool pass = c.verdict == up::Verdict::Pass;
        col->addWidget(hrow({dot(pass ? Role::ok : Role::danger), label(q(up::label(c.check)), "caption"),
                             label(pass ? QStringLiteral("pass") : QStringLiteral("harmful"), "caption", pass ? "ok" : "danger"), nullptr}));
        if (!c.details.empty()) col->addWidget(folded({}, qlist(c.details), DETAIL_LINES));
    }
    return w;
}

// Each peer's app version against this one: behind, current, ahead, or no shared protocol.
QWidget* peer_list(const std::vector<up::PeerStanding>& peers) {
    if (peers.empty()) return label(QStringLiteral("No peers yet."), "label", "muted");
    auto* w = new QWidget;
    auto* col = flush(w);
    const auto behind = std::ranges::count_if(peers, [](const auto& p) { return p.standing.kind == up::Standing::Kind::Behind; });
    col->addWidget(label(behind == 0   ? QStringLiteral("No peer is behind.")
                         : behind == 1 ? QStringLiteral("1 peer is behind.")
                                       : QStringLiteral("%1 peers are behind.").arg(behind),
                         "label", "muted"));
    using K = up::Standing::Kind;
    for (const auto& p : peers) {
        const auto& s = p.standing;
        const auto [n, one, many] = s.majors > 0   ? std::tuple{s.majors, "major", "majors"}
                                    : s.minors > 0 ? std::tuple{s.minors, "minor", "minors"}
                                                   : std::tuple{s.patches, "patch", "patches"};
        const auto [role, tone, text] =
            !p.can_talk             ? std::tuple{Role::danger, "danger", QStringLiteral("can't talk: no shared protocol")}
            : s.kind == K::Current  ? std::tuple{Role::ok, "ok", QStringLiteral("current")}
            : s.kind == K::Ahead    ? std::tuple{Role::text3, "muted", QStringLiteral("ahead of this app")}
            : s.kind == K::Unknown  ? std::tuple{Role::text3, "muted", QStringLiteral("version unknown")}
            : n == 0                ? std::tuple{Role::warn, "warn", QStringLiteral("behind (prerelease)")}
                                    : std::tuple{Role::warn, "warn", QStringLiteral("behind by %1 %2").arg(n).arg(QLatin1StringView(n == 1 ? one : many))};
        QStringList shared;
        for (const auto& proto : p.protocols)
            shared << q(proto.family) + (proto.shared ? QStringLiteral(" %1").arg(*proto.shared) : QStringLiteral(" none"));
        col->addWidget(hrow({dot(role), label(p.name ? q(*p.name) : q(p.node.substr(0, 12)) + QStringLiteral("…"), "label"),
                             label(p.app_version ? q(p.app_version->to_string()) : QStringLiteral("unknown"), "mono"),
                             label(text, "label", tone), label(shared.join(QStringLiteral(" · ")), "caption", "muted"), nullptr}));
    }
    return w;
}

class UpdatesSection : public QWidget {
  public:
    explicit UpdatesSection(Workbench& wb);
    void refresh();
    void check_all();
    void commands(SettingsHost& host);

  private:
    void open_updater();
    QWidget* settings_form();
    void step(const std::string& id, std::function<std::optional<std::string>()> job);
    QWidget* product(const up::ProductStatus& p);
    QWidget* actions(const up::ProductStatus& p);
    QWidget* details(const up::ProductStatus& p);
    void count_turns();
    void save_pins();
    [[nodiscard]] std::optional<std::string> swap_note(const up::Updater& u, const std::string& id, const Result<up::SwapOutcome>& r) const;

    Workbench& wb_;
    std::optional<up::Updater> updater_;
    QString error_;
    std::shared_ptr<up::TurnGate> turns_ = std::make_shared<up::TurnGate>();
    std::size_t running_ = 0;
    std::set<std::string> busy_, open_;
    bool checking_ = false;
    std::map<std::string, fs::path> managed_;
    QVBoxLayout* rows_;
    QVBoxLayout* peers_;
    QLabel* rate_;
    QTimer timer_;
};

UpdatesSection::UpdatesSection(Workbench& wb) : wb_(wb) {
    auto* content = new QWidget;
    auto* box = column(content, Size::m, Size::m);
    box->addWidget(section_header(QStringLiteral("Updates"), {button(QStringLiteral("Check all"), "ghost", [this] { check_all(); })}));
    box->addWidget(note(QStringLiteral("Updates install side by side, pass the gate checks, and swap in between sessions. "
                                       "The previous version stays for rollback.")));
    auto* rows = new QWidget;
    rows_ = flush(rows);
    box->addWidget(rows);
    rate_ = label({}, "caption", "muted");
    box->addWidget(rate_);
    box->addWidget(section_header(QStringLiteral("Peers")));
    auto* peers = new QWidget;
    peers_ = flush(peers);
    box->addWidget(peers);
    box->addWidget(settings_form());
    box->addStretch(1);
    flush(this)->addWidget(scroller(content));

    QObject::connect(&wb.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent& e) {
        using K = SessionEvent::Kind;
        if (e.kind == K::TurnStarted || e.kind == K::TurnEnded || e.kind == K::Closed || e.kind == K::Loaded || e.kind == K::Busy)
            count_turns();
    });
    // A turn starts as its prompt goes out: a swap must not slip in before it.
    wb.runtime.before_send.push_back([this](const SessionId&, contracts::Prompt&) {
        turns_->begin();
        ++running_;
    });
    wb.runtime.contribute.push_back([this](contracts::SessionConfig& config, const Target& target) {
        // The updater names Claude Code's product `claude`.
        const std::string_view product = target.harness == "claude-code" ? std::string_view("claude") : target.harness;
        if (auto it = managed_.find(std::string(product)); it != managed_.end()) config.executable = it->second;
    });
    QObject::connect(&timer_, &QTimer::timeout, this, [this] { check_all(); });
    open_updater();
    check_all();
}

void UpdatesSection::open_updater() {
    const auto config = wb_.services.read_config().updater;
    QStringList problems;
    auto app = up::Version::parse(APP_VERSION);
    up::UpdaterConfig uc{.root = wb_.services.data / "updates", .products = up::default_products(*app)};
    uc.probes = gate_probes(uc.probe_timeout);
    if (config.github_token && !config.github_token->empty()) uc.github_token = config.github_token;
    for (const auto& key : config.trusted_keys) {
        if (auto parsed = up::parse_public_key(key)) uc.trusted_keys.push_back(*parsed);
        else problems << QStringLiteral("updater.trusted_keys: ") + q(parsed.error().to_string());
    }
    auto opened = up::Updater::open(std::move(uc));
    if (!opened) {
        updater_.reset();
        error_ = QStringLiteral("Updates are unavailable: ") + q(opened.error().to_string());
    } else {
        updater_ = std::move(*opened);
        error_.clear();
        std::map<std::string, up::Version> pins;
        for (const auto& [id, pin] : config.pins) {
            if (auto v = up::Version::parse(trim_v(pin))) pins.emplace(id, *v);
            else problems << q("updater.pins." + id + ": " + v.error().to_string());
        }
        if (auto set = updater_->set_pins(std::move(pins)); !set) problems << q("updater.pins: " + set.error().to_string());
    }
    if (!problems.isEmpty()) notify(problems.join(QStringLiteral("; ")));
    timer_.start(std::chrono::seconds(std::max<std::uint64_t>(config.check_interval_secs, 60)));
    refresh();
}

QWidget* UpdatesSection::settings_form() {
    auto* w = new QWidget;
    auto* box = flush(w);
    box->addWidget(section_header(QStringLiteral("Update settings")));
    const auto config = wb_.services.read_config().updater;
    auto* hours = new QSpinBox;
    hours->setRange(1, 24 * 7);
    hours->setSuffix(QStringLiteral(" h"));
    hours->setValue(static_cast<int>(std::max<std::uint64_t>(config.check_interval_secs / 3600, 1)));
    auto* token = line(q(config.github_token.value_or("")), QStringLiteral("GitHub token (optional, raises the rate limit)"), {});
    token->setEchoMode(QLineEdit::Password);
    auto* keys = new ListEditor(QStringLiteral("Trusted release key (hex Ed25519)"));
    keys->set_items(qlist(config.trusted_keys));
    auto* form = new QFormLayout;
    form->addRow(QStringLiteral("Check every"), hours);
    form->addRow(QStringLiteral("GitHub token"), token);
    form->addRow(QStringLiteral("Trusted keys"), keys);
    box->addLayout(form);
    box->addWidget(hrow({nullptr, button(QStringLiteral("Save"), "secondary", [this, hours, token, keys] {
                             const bool saved = wb_.services.edit_config("update settings", [&](auto& c) {
                                 c.updater.check_interval_secs = static_cast<std::uint64_t>(hours->value()) * 3600;
                                 const auto t = str(token->text());
                                 c.updater.github_token = t.empty() ? std::nullopt : std::optional(t);
                                 c.updater.trusted_keys = slist(keys->items());
                             });
                             if (saved) open_updater();
                         })}));
    return w;
}

void UpdatesSection::refresh() {
    clear(rows_);
    clear(peers_);
    peers_->addWidget(peer_list(wb_.services.node ? peer_standings(*wb_.services.node, *up::Version::parse(APP_VERSION)) : std::vector<up::PeerStanding>{}));
    if (!updater_) {
        rows_->addWidget(note(error_, "danger"));
        return;
    }
    const auto overview = updater_->overview();
    managed_.clear();
    int waiting = 0;
    for (const auto& p : overview.products) {
        if (p.installed.kind == up::InstalledStatus::Kind::Managed) managed_.emplace(p.id, p.installed.path);
        if (p.current && (p.offer || p.held || p.pending_swap || p.restart_required)) ++waiting;
        rows_->addWidget(product(p));
    }
    if (wb_.window) wb_.window->sidebar().set_updates(waiting);
    rate_->setText(overview.github_rate_limit
                       ? QStringLiteral("GitHub API: %1 requests left this hour").arg(overview.github_rate_limit->remaining)
                       : QString());
}

void UpdatesSection::step(const std::string& id, std::function<std::optional<std::string>()> job) {
    if (!updater_ || busy_.contains(id)) return;
    busy_.insert(id);
    refresh();
    async(this, std::move(job), [this, id](std::optional<std::string> note) {
        busy_.erase(id);
        if (id.empty()) checking_ = false;
        refresh();
        if (note) notify(q(*note));
    });
}

void UpdatesSection::check_all() {
    if (!updater_ || checking_) return;
    checking_ = true;
    step({}, [u = *updater_]() -> std::optional<std::string> {
        u.detect();
        const auto results = u.check_all();
        const auto failed = std::ranges::count_if(results, [](const auto& r) { return !r.second.has_value(); });
        if (failed == 0) return std::nullopt;
        return failed == 1 ? std::string("1 update feed couldn't be read; see Updates")
                           : std::to_string(failed) + " update feeds couldn't be read; see Updates";
    });
}

std::optional<std::string> UpdatesSection::swap_note(const up::Updater& u, const std::string& id,
                                                     const Result<up::SwapOutcome>& outcome) const {
    if (!outcome) return outcome.error().to_string();
    std::string name = id;
    bool app = false;
    for (const auto& spec : u.config().products)
        if (spec.product.id == id) name = spec.label, app = spec.product.kind.kind == up::ProductKind::Kind::App;
    switch (outcome->type) {
    case up::SwapOutcome::Type::Deferred: return name + " swaps in once the running turn ends";
    case up::SwapOutcome::Type::AlreadyActive: return std::nullopt;
    case up::SwapOutcome::Type::Swapped:
        if (app) return name + " " + outcome->to.to_string() + " is installed; restart Loa to use it";
        return name + " is now " + outcome->to.to_string() + "; new sessions use it";
    }
    return std::nullopt;
}

QWidget* UpdatesSection::actions(const up::ProductStatus& p) {
    if (busy_.contains(p.id) || (checking_ && busy_.contains({}))) return label(QStringLiteral("Working…"), "caption", "muted");
    auto* row = hrow({});
    auto* box = row->layout();
    const auto u = *updater_;
    const auto id = p.id;
    auto add = [&](const QString& text, const char* kind, std::function<std::optional<std::string>()> job) {
        box->addWidget(button(text, kind, [this, id, job = std::move(job)] { step(id, job); }));
    };
    auto choose = [&](const QString& text, const char* kind, up::HoldChoice c) {
        box->addWidget(button(text, kind, [this, u, id, c] {
            std::optional<std::string> note;
            if (auto chosen = u.choose(id, c); chosen && *chosen) note = swap_note(u, id, u.swap(id, *turns_));
            save_pins();
            refresh();
            if (note) notify(q(*note));
        }));
    };
    const bool staged = p.offer && std::ranges::find(p.staged, p.offer->version) != p.staged.end();
    if (p.held) {
        choose(QStringLiteral("Update anyway to %1").arg(q(p.held->version.to_string())), "danger", up::HoldChoice::UpdateAnyway);
        if (p.current) choose(QStringLiteral("Pin %1").arg(q(p.current->to_string())), "ghost", up::HoldChoice::PinCurrent);
        choose(QStringLiteral("Wait"), "ghost", up::HoldChoice::Wait);
    } else if (p.pending_swap) {
        add(QStringLiteral("Swap to %1").arg(q(p.pending_swap->to_string())), "primary",
            [this, u, id, turns = turns_] { return swap_note(u, id, u.swap(id, *turns)); });
    } else if (p.offer && !staged) {
        add(QStringLiteral("Download %1").arg(q(p.offer->version.to_string())), "primary", [u, id]() -> std::optional<std::string> {
            if (auto r = u.stage(id); !r) return r.error().to_string();
            return std::nullopt;
        });
    } else if (p.offer && (!p.report || p.report->to != p.offer->version)) {
        add(QStringLiteral("Run gate checks"), "primary", [this, u, id, turns = turns_]() -> std::optional<std::string> {
            auto report = u.gate(id);
            if (!report) return report.error().to_string();
            if (report->is_clean()) return swap_note(u, id, u.swap(id, *turns));
            return id + " " + report->to.to_string() + " held: gate checks found harmful changes";
        });
    }
    if (p.kind.kind == up::ProductKind::Kind::App && staged)
        add(QStringLiteral("Verify signature"), "ghost", [u, id]() -> std::optional<std::string> {
            if (auto r = u.verify(id); !r) return r.error().to_string();
            return std::nullopt;
        });
    if (p.active && p.active->previous)
        add(QStringLiteral("Roll back to %1").arg(q(p.active->previous->to_string())), "ghost",
            [this, u, id, turns = turns_] { return swap_note(u, id, u.rollback(id, *turns)); });
    if (p.pin)
        box->addWidget(button(QStringLiteral("Unpin"), "ghost", [this, u, id] {
            if (auto r = u.unpin(id); !r) report(u"Unpin", r.error());
            save_pins();
            refresh();
        }));
    add(QStringLiteral("Check"), "ghost", [u, id]() -> std::optional<std::string> {
        if (auto r = u.check(id); !r) return r.error().to_string();
        return std::nullopt;
    });
    return row;
}

QWidget* UpdatesSection::details(const up::ProductStatus& p) {
    auto* w = new QWidget;
    auto* col = flush(w);
    auto* facts = new QFormLayout;
    using I = up::InstalledStatus::Kind;
    const auto& i = p.installed;
    const QString in_use = i.kind == I::Unknown   ? QStringLiteral("not looked for yet")
                           : i.kind == I::Running ? QStringLiteral("this app")
                           : i.kind == I::Managed ? q(i.path.string()) + QStringLiteral(" (installed by the updater)")
                           : i.kind == I::System  ? q(i.path.string())
                                                  : QStringLiteral("not installed: ") + q(i.reason);
    const QString checked = p.last_check_unix ? QStringLiteral("checked ") + format_age(static_cast<std::int64_t>(*p.last_check_unix) * 1000)
                                              : QStringLiteral("not checked yet");
    facts->addRow(QStringLiteral("Feed"), label(q(p.source) + QStringLiteral(" · ") + checked, "caption"));
    if (p.newest) facts->addRow(QStringLiteral("Newest release"), label(version(p.newest), "caption"));
    facts->addRow(QStringLiteral("In use"), label(in_use, "caption"));
    if (p.active)
        facts->addRow(QStringLiteral("Active"), label(QStringLiteral("%1 (rollback to %2)").arg(q(p.active->current.to_string()),
                                                                                             version(p.active->previous)),
                                                      "caption"));
    std::vector<std::string> staged;
    for (const auto& v : p.staged) staged.push_back(v.to_string());
    facts->addRow(QStringLiteral("Staged"), label(staged.empty() ? QStringLiteral("none") : q(join(staged)), "caption"));
    if (p.pin) facts->addRow(QStringLiteral("Pinned"), label(version(p.pin), "caption"));
    if (p.waiting_past) facts->addRow(QStringLiteral("Waiting"), label(QStringLiteral("skipping %1 and older").arg(version(p.waiting_past)), "caption"));
    if (p.kind.kind == up::ProductKind::Kind::App) {
        using S = up::SignatureStatus::Kind;
        const QString sig = !p.signature                          ? QStringLiteral("not checked (download the update first)")
                            : p.signature->kind == S::Verified      ? QStringLiteral("verified with a trusted key")
                            : p.signature->kind == S::Unsigned      ? QStringLiteral("unsigned: it will not be swapped in")
                            : p.signature->kind == S::NoTrustedKeys ? QStringLiteral("no trusted release key configured")
                                                                    : q(p.signature->reason);
        facts->addRow(QStringLiteral("Signature"), label(sig, "caption"));
    }
    col->addLayout(facts);
    col->addWidget(p.report ? gate_report(*p.report) : label(QStringLiteral("No gate report yet."), "caption", "muted"));
    if (!first_line(p.changelog).isEmpty()) col->addWidget(folded(QStringLiteral("Release notes"), q(p.changelog).split(QLatin1Char('\n')), NOTE_LINES));
    return w;
}

QWidget* UpdatesSection::product(const up::ProductStatus& p) {
    auto* w = new QWidget;
    auto* col = flush(w);
    const bool open = open_.contains(p.id);
    auto* name = button(q(p.label), "flat", [this, id = p.id] {
        if (!open_.erase(id)) open_.insert(id);
        refresh();
    });
    name->setIcon(qicon(open ? Icon::ChevronDown : Icon::ChevronRight));
    using K = up::ProductKind::Kind;
    const char* kind = p.kind.kind == K::App ? "app" : p.kind.kind == K::Omp ? "omp" : "harness";
    const QString versions = !p.current ? QStringLiteral("not installed")
                             : p.offer  ? QStringLiteral("%1 → %2").arg(q(p.current->to_string()), q(p.offer->version.to_string()))
                                        : q(p.current->to_string());
    col->addWidget(hrow({name, label(QLatin1String(kind), "caption", "muted"), label(versions, "mono"), nullptr}));
    auto [role, tone, text] = p.error              ? std::tuple{Role::danger, "danger", QStringLiteral("The feed couldn't be read")}
                              : p.held             ? std::tuple{Role::warn, "warn", QStringLiteral("Held: gate checks found harmful changes")}
                              : p.pending_swap     ? std::tuple{Role::accent, "accent", running_ ? QStringLiteral("Swaps in once the running turn ends")
                                                                                                  : QStringLiteral("Ready to swap")}
                              : p.restart_required ? std::tuple{Role::warn, "warn", QStringLiteral("Restart Loa to use the new version")}
                              : p.offer            ? std::tuple{Role::accent, "accent", QStringLiteral("Update available")}
                              : !p.current         ? std::tuple{Role::text3, "muted", QStringLiteral("Not installed")}
                                                   : std::tuple{Role::ok, "ok", QStringLiteral("Up to date")};
    // Actions share the status line, so the title line never overflows a narrow pane.
    col->addWidget(hrow({dot(role), label(text, "label", tone), nullptr, actions(p)}));
    if (p.error) col->addWidget(note(q(*p.error), "danger"));
    if (open) col->addWidget(details(p));
    return card(w);
}

void UpdatesSection::count_turns() {
    std::size_t running = 0;
    for (const auto& [_, s] : wb_.runtime.sessions())
        if (s.busy) ++running;
    for (; running_ < running; ++running_) turns_->begin();
    for (; running_ > running; --running_) turns_->end();
    if (running_ == 0 && updater_) {
        QStringList notes;
        for (const auto& [id, outcome] : updater_->apply_pending(*turns_))
            if (auto n = swap_note(*updater_, id, outcome)) notes << q(*n);
        if (!notes.isEmpty()) notify(notes.join(QStringLiteral("; ")));
        refresh();
    }
}

void UpdatesSection::save_pins() {
    std::map<std::string, std::string> pins;
    for (const auto& p : updater_->overview().products)
        if (p.pin) pins.emplace(p.id, p.pin->to_string());
    wb_.services.edit_config("pins", [&](auto& c) { c.updater.pins = std::move(pins); });
}

void UpdatesSection::commands(SettingsHost& host) {
    wb_.commands.add({.id = "updater.open", .title = "Updates", .section = "Commands",
                      .run = [&host](const QString&) { host.open(QStringLiteral("updates")); }});
    wb_.commands.add({.id = "updater.check", .title = "Check for updates", .section = "Commands", .run = [this, &host](const QString&) {
                          host.open(QStringLiteral("updates"));
                          check_all();
                      }});
}

// ---- harnesses -----------------------------------------------------------------------------

QString status_word(const Harness& h, bool probing) {
    if (!h.availability || probing) return QStringLiteral("Checking…");
    switch (h.availability->status) {
    case AvailabilityStatus::Ready: return QStringLiteral("Ready");
    case AvailabilityStatus::NotInstalled: return QStringLiteral("Not installed");
    case AvailabilityStatus::Unreachable: return QStringLiteral("Not running");
    case AvailabilityStatus::Incompatible: return QStringLiteral("Incompatible");
    case AvailabilityStatus::Failed: return QStringLiteral("Failed");
    case AvailabilityStatus::Unknown: break;
    }
    return QStringLiteral("Unknown");
}

class HarnessesSection : public QWidget {
  public:
    explicit HarnessesSection(Workbench& wb);
    void rebuild();
    void commands(SettingsHost& host);

  private:
    QWidget* row(const Harness& h);
    Workbench& wb_;
    QVBoxLayout* rows_;
    QPushButton* recheck_;
};

HarnessesSection::HarnessesSection(Workbench& wb) : wb_(wb) {
    auto* content = new QWidget;
    auto* box = column(content, Size::m, Size::m);
    recheck_ = button(QStringLiteral("Recheck"), "secondary", [this] {
        wb_.runtime.probe();
        rebuild();
    });
    box->addWidget(section_header(QStringLiteral("Harnesses"), {recheck_}));
    auto* rows = new QWidget;
    rows_ = flush(rows);
    box->addWidget(rows);
    box->addStretch(1);
    flush(this)->addWidget(scroller(content));
    QObject::connect(&wb.runtime, &SessionRuntime::harnessesChanged, this, [this] { rebuild(); });
    rebuild();
}

void HarnessesSection::rebuild() {
    clear(rows_);
    recheck_->setEnabled(!wb_.runtime.probing());
    recheck_->setText(wb_.runtime.probing() ? QStringLiteral("Checking…") : QStringLiteral("Recheck"));
    for (const auto& h : wb_.runtime.harnesses()) rows_->addWidget(row(h));
}

QWidget* HarnessesSection::row(const Harness& h) {
    auto* w = new QWidget;
    auto* col = flush(w, Size::xs);
    const bool ready = h.availability && h.availability->is_ready();
    const bool unknown = !h.availability || h.availability->status == AvailabilityStatus::Unknown;
    const char* tone = ready ? "ok" : unknown ? "muted" : "danger";
    auto* title = hrow({dot(ready ? Role::ok : unknown ? Role::text3 : Role::danger), label(q(h.label)),
                        label(status_word(h, !h.availability), "label", tone), nullptr});
    if (wb_.runtime.next_harness() == h.id) title->layout()->addWidget(label(QStringLiteral("New sessions"), "label", "accent"));
    else if (h.available)
        title->layout()->addWidget(button(QStringLiteral("Use"), "secondary", [this, id = h.id] { wb_.runtime.switch_harness(id); }));
    col->addWidget(title);
    const auto version = h.availability ? h.availability->version : std::nullopt;
    if (h.detail && h.detail != version) col->addWidget(note(q(*h.detail)));
    if (version) col->addWidget(note(QStringLiteral("Version ") + q(*version)));
    if (h.traits.server_url) {
        col->addWidget(note(QStringLiteral("Server ") + q(h.program)));
    } else {
        if (h.executable) col->addWidget(label(q(h.executable->string()), "mono", "muted"));
        auto* field = line(h.configured ? q(h.configured->string()) : QString(), q(h.program), {});
        field->setAccessibleName(QStringLiteral("executable of ") + q(h.id));
        auto save = [this, id = h.id, field] {
            const auto text = str(field->text());
            wb_.runtime.set_executable(id, text.empty() ? std::nullopt : std::optional<fs::path>(text));
        };
        QObject::connect(field, &QLineEdit::returnPressed, field, save);
        col->addWidget(hrow({field, button(QStringLiteral("Save"), "secondary", save)}));
    }
    return card(w);
}

void HarnessesSection::commands(SettingsHost& host) {
    wb_.commands.add({.id = "harness.", .section = "Harness", .each = [this] {
        std::vector<Command> out;
        for (const auto& h : wb_.runtime.harnesses())
            if (h.available)
                out.push_back({.id = "harness." + q(h.id), .title = "Switch harness: " + q(h.label), .section = "Harness",
                               .run = [this, id = h.id](const QString&) { wb_.runtime.switch_harness(id); }});
        return out;
    }});
    wb_.commands.add({.id = "harness.recheck", .title = "Recheck harness availability", .section = "Harness",
                      .run = [this, &host](const QString&) {
                          host.open(QStringLiteral("harnesses"));
                          wb_.runtime.probe();
                          rebuild();
                      }});
}

// ---- rules and skills ----------------------------------------------------------------------

struct Skill {
    std::string name, description;
    fs::path dir;
    bool project = false;
};

// Skill folders (a `SKILL.md` each) under omp's agent directory and the project.
std::vector<Skill> find_skills(const fs::path& agent_dir, const fs::path& project) {
    std::vector<Skill> out;
    for (const auto& [root, in_project] : {std::pair{agent_dir / "skills", false}, std::pair{project / ".omp" / "skills", true}}) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            const auto file = entry.path() / "SKILL.md";
            if (!fs::is_regular_file(file, ec)) continue;
            Skill s{entry.path().filename().string(), {}, entry.path(), in_project};
            std::ifstream in(file);
            for (std::string l; std::getline(in, l);)
                if (l.starts_with("description:")) {
                    s.description = str(q(l.substr(12)).remove(QLatin1Char('"')));
                    break;
                }
            out.push_back(std::move(s));
        }
    }
    std::ranges::sort(out, {}, &Skill::name);
    return out;
}

class RulesSection : public QWidget {
  public:
    explicit RulesSection(Workbench& wb);
    void load();

  private:
    void save();
    Workbench& wb_;
    OmpGate gate_;
    std::optional<omp::OmpFiles> files_;
    QPlainTextEdit* rules_ = nullptr;
    QVBoxLayout* skills_ = nullptr;
};

RulesSection::RulesSection(Workbench& wb) : wb_(wb) {
    gate_ = OmpGate::make(this, [this] {
    auto* content = new QWidget;
    auto* box = column(content, Size::m, Size::m);
    box->addWidget(section_header(QStringLiteral("Rules"), {button(QStringLiteral("Reload"), "ghost", [this] { load(); })}));
    box->addWidget(note(QStringLiteral("omp's RULES.md, read by every omp session. Workflow sections are edited in Workflows.")));
    rules_ = editor({}, {});
    rules_->setMinimumHeight(theme().size(Size::list_width));
    box->addWidget(rules_);
    box->addWidget(hrow({nullptr, button(QStringLiteral("Save"), "primary", [this] { save(); })}));
    box->addWidget(section_header(QStringLiteral("Skills")));
    auto* skills = new QWidget;
    skills_ = flush(skills);
    box->addWidget(skills);
    box->addStretch(1);
    return scroller(content);
    }(), QStringLiteral("rules and skills"));
}

void RulesSection::load() {
    if (!gate_.update(wb_)) return;
    async(this, [service = wb_.services.models] { return service->files(); }, [this](Result<omp::OmpFiles> files) {
        if (!files) return notify(q(files.error().to_string()));
        files_ = std::move(*files);
        std::ifstream in(files_->rules());
        std::stringstream text;
        text << in.rdbuf();
        rules_->setPlainText(q(text.str()));
        clear(skills_);
        const auto skills = find_skills(files_->agent_dir, wb_.runtime.cwd());
        if (skills.empty()) skills_->addWidget(note(QStringLiteral("No skills found in omp's skills folder or the project's .omp/skills.")));
        for (const auto& s : skills) {
            auto* open = icon_button(Icon::Folder, QStringLiteral("Open folder"),
                                     [dir = s.dir] { QDesktopServices::openUrl(QUrl::fromLocalFile(q(dir.string()))); });
            auto* text = new QWidget;
            auto* col = flush(text, Size::xs);
            col->addWidget(label(q(s.name) + (s.project ? QStringLiteral(" · project") : QString())));
            if (!s.description.empty()) col->addWidget(note(q(s.description)));
            skills_->addWidget(card(hrow({text, nullptr, open})));
        }
    });
}

void RulesSection::save() {
    if (!files_) return;
    if (auto r = runtime::fs::write_atomic(files_->rules(), rules_->toPlainText().toStdString()); !r) return report(u"RULES.md", r.error());
    notify_ok(QStringLiteral("Saved RULES.md. omp sessions started from now on follow it."));
}

} // namespace

// ---- the host ------------------------------------------------------------------------------

SettingsHost::SettingsHost(Workbench& wb) : wb_(wb) {
    wb.settings = this;
    auto* box = new QHBoxLayout(this);
    box->setContentsMargins(0, 0, 0, 0);
    auto* side = new QWidget;
    look(side, "side");
    auto* sbox = column(side, Size::s, Size::xs);
    sbox->addWidget(section_header(QStringLiteral("Settings"), {icon_button(Icon::X, QStringLiteral("Close"), [this] {
                                                                    if (wb_.window) wb_.window->close_screen();
                                                                })}));
    nav_ = new QListWidget;
    nav_->setFixedWidth(theme().size(Size::nav_width));
    nav_->setFrameShape(QFrame::NoFrame);
    look(nav_, "side");
    sbox->addWidget(nav_, 1);
    stack_ = new QStackedWidget;
    box->addWidget(side);
    box->addWidget(stack_, 1);
    QObject::connect(nav_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row < 0) return;
        stack_->setCurrentIndex(row);
        if (shown_[static_cast<std::size_t>(row)]) shown_[static_cast<std::size_t>(row)]();
    });

    auto* general = new GeneralSection(wb);
    auto* agents = new AgentsSection(wb);
    auto* workflows = new WorkflowsSection(wb);
    auto* updates = new UpdatesSection(wb);
    auto* harnesses = new HarnessesSection(wb);
    auto* rules = new RulesSection(wb);
    add(QStringLiteral("general"), QStringLiteral("General"), Icon::SlidersHorizontal, general, [general] { general->load(); });
    add(QStringLiteral("models"), QStringLiteral("Models"), Icon::Brain, models_section(wb));
    add(QStringLiteral("agents"), QStringLiteral("Agents"), Icon::Bot, agents, [agents] { agents->load(); });
    add(QStringLiteral("workflows"), QStringLiteral("Workflows"), Icon::GitFork, workflows, [workflows] { workflows->load(); });
    add(QStringLiteral("updates"), QStringLiteral("Updates"), Icon::ArrowUp, updates, [updates] { updates->refresh(); });
    add(QStringLiteral("harnesses"), QStringLiteral("Harnesses"), Icon::Cpu, harnesses, [harnesses] { harnesses->rebuild(); });
    add(QStringLiteral("rules"), QStringLiteral("Rules & skills"), Icon::FileText, rules, [rules] { rules->load(); });
    add(QStringLiteral("peers"), QStringLiteral("Peers"), Icon::Globe, peers_section(wb));

    general->commands();
    agents->commands(*this);
    workflows->commands(*this);
    updates->commands(*this);
    harnesses->commands(*this);
    wb.commands.add({.id = "settings.open", .title = "Settings", .section = "Commands",
                     .run = [this](const QString& args) { open(args.isEmpty() ? QStringLiteral("general") : args.trimmed()); }});
    // The palette and the composer list what the agents and workflows offer from the start.
    if (omp_active(wb)) {
        agents->load();
        workflows->load();
    }
}

void SettingsHost::add(const QString& id, const QString& title, Icon icon, QWidget* body, std::function<void()> shown) {
    ids_ << id;
    shown_.push_back(std::move(shown));
    new QListWidgetItem(qicon(icon), title, nav_);
    stack_->addWidget(body);
}

void SettingsHost::open(const QString& id) {
    if (wb_.window) wb_.window->show_screen(QStringLiteral("settings"), this);
    const int row = std::max(0, static_cast<int>(ids_.indexOf(id)));
    if (nav_->currentRow() != row) nav_->setCurrentRow(row);
    else if (shown_[static_cast<std::size_t>(row)]) shown_[static_cast<std::size_t>(row)]();
}

} // namespace loa::ui
