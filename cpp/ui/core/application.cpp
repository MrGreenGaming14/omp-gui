#include "core/application.hpp"

#include <cstdio>
#include <string_view>

#include <QApplication>
#include <QSysInfo>
#include <QVBoxLayout>

#include <asio/awaitable.hpp>

#include "core/async.hpp"
#include "core/main_window.hpp"
#include "core/usage.hpp"
#include "kit/theme.hpp"
#include "kit/widgets.hpp"
#include "loa/harness/harness.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/fs.hpp"
#include "panel/diff.hpp"
#include "panel/tools.hpp"
#include "sandbox/sandbox.hpp"
#include "session/composer.hpp"
#include "session/decisions.hpp"
#include "session/runtime.hpp"
#include "session/sessions.hpp"
#include "session/transcript.hpp"
#include "settings/projects.hpp"
#include "settings/peers.hpp"
#include "settings/settings.hpp"
#include "surface/surfaces.hpp"
#include "terminal/terminal.hpp"

namespace loa::ui {
namespace {

namespace fs = std::filesystem;

runtime::Executor* g_executor = nullptr;

constexpr std::string_view USAGE = "usage: loa-qt [folder]\n       loa-qt omp-bridge [args…]\n";

fs::path data_dir() {
    if (auto dir = runtime::fs::data_dir("loa")) return *dir;
    return fs::temp_directory_path() / "loa";
}

// The launch folder when it is a directory, else the current directory, else the temp folder.
fs::path starting_folder(const std::optional<std::string>& arg) {
    std::error_code ec;
    if (arg && fs::is_directory(*arg, ec))
        if (auto canonical = fs::canonical(*arg, ec); !ec) return canonical;
    if (!arg)
        if (auto cwd = fs::current_path(ec); !ec) return cwd;
    return fs::temp_directory_path();
}

std::string hostname() {
    auto name = QSysInfo::machineHostName().trimmed().toStdString();
    return name.empty() ? std::string("this device") : name;
}

// omp's one-shot small model as the projects library's digest call; empty without omp on `PATH`.
projects::Summarize small_model() {
    if (!runtime::fs::which("omp")) return {};
    return [](std::optional<std::string> model, const std::string& instructions,
              const std::string& transcript) -> Result<std::pair<std::string, std::optional<std::string>>> {
        std::string name = model.value_or("smol");
        while (name.starts_with('@')) name.erase(0, 1);
        auto answer = harness::summarize(instructions, transcript, std::move(model));
        if (!answer) return std::unexpected(std::move(answer.error()));
        return std::pair{std::move(*answer), std::optional(std::move(name))};
    };
}

// The node key: the keychain's or key file's, else a temporary one with a warning.
Result<std::pair<trust::NodeIdentity, trust::KeySource>> load_identity(const fs::path& data, std::vector<std::string>& warnings) {
    auto loaded = trust::load_app_identity(data);
    if (loaded) return std::move(*loaded);
    const auto error = loaded.error().to_string();
    warnings.push_back("Neither the OS keychain nor the key file works (" + error + "); this node uses a temporary key until restart");
    auto generated = trust::NodeIdentity::generate();
    if (!generated) return fail(Errc::io, "Can't create a node key: " + generated.error().to_string());
    return std::pair{std::move(*generated), trust::KeySource(trust::key_source::Memory{error})};
}

QString qs(const std::string& s) { return QString::fromStdString(s); }

} // namespace

// ---- PeerAccess ---------------------------------------------------------------------------------

void PeerAccess::set(bus::Authorize authorize) {
    std::unique_lock lock(mutex_);
    inner_ = std::move(authorize);
}

Result<> PeerAccess::authorize(const bus::SessionId& session, const bus::NodeKey& requester, const core::Draft& draft,
                               const core::Dom& dom) const {
    bus::Authorize inner;
    {
        std::shared_lock lock(mutex_);
        inner = inner_;
    }
    if (!inner) return fail(Errc::permission_denied, "this node has issued no grants");
    return inner(session, requester, draft, dom);
}

// ---- Services -----------------------------------------------------------------------------------

Result<std::unique_ptr<Services>> Services::load(std::optional<std::string> folder, fs::path data) {
    if (data.empty()) data = data_dir();
    // On a first run nothing has created the data directory yet.
    std::error_code ec;
    fs::create_directories(data, ec);
    if (ec) return fail(Errc::io, "Can't create the data directory " + data.string() + ": " + ec.message());
    std::vector<std::string> warnings;
    auto identity = load_identity(data, warnings);
    if (!identity) return std::unexpected(identity.error());
    auto key = identity->first.public_key().to_string();
    auto s = std::unique_ptr<Services>(new Services{.data = data,
                                                    .sessions = data / "sessions",
                                                    .omp = data / "omp",
                                                    .home = runtime::fs::home().value_or("."),
                                                    .workspace = starting_folder(folder),
                                                    .config = settings::Store::in_dir(data),
                                                    .identity = std::move(identity->first),
                                                    .key_source = std::move(identity->second),
                                                    .node_key = std::move(key),
                                                    .node_label = hostname()});
    s->warnings = std::move(warnings);
    s->peer_access = std::make_shared<PeerAccess>();
    const auto grants_path = data / "grants.sqlite";
    auto grants = trust::Store::open(grants_path, s->identity);
    if (!grants) return fail(Errc::io, "Can't open the grant store " + grants_path.string() + ": " + grants.error().to_string());
    s->grants = std::move(*grants);
    s->mcp = std::make_shared<mcp::Manager>(mcp::Manager::make(mcp::Options{}, s->config));
    s->bus = std::make_shared<bus::Bus>();
    s->library = std::make_shared<session::Library>(
        s->sessions, *s->bus, trust::to_bus(s->identity.public_key()),
        [access = s->peer_access](const bus::SessionId& session, const bus::NodeKey& requester, const core::Draft& draft,
                                  const core::Dom& dom) { return access->authorize(session, requester, draft, dom); });
    s->models = std::make_shared<models::Service>(models::default_parts());
    // Digests, compaction and the advisor run on omp's `smol` role.
    s->summarize = small_model();
    return s;
}

settings::Config Services::read_config() const {
    auto loaded = config.load();
    if (loaded) return std::move(*loaded);
    notify(QStringLiteral("Can't read the settings, using the defaults: %1").arg(qs(loaded.error().to_string())));
    return {};
}

// ---- executor -----------------------------------------------------------------------------------

runtime::Executor& executor() { return *g_executor; }

void run_task(runtime::Task task, std::function<void()> done) {
    g_executor->spawn([](runtime::Task t, std::function<void()> then) -> runtime::Task {
        co_await std::move(t);
        if (then) post(QCoreApplication::instance(), std::move(then));
    }(std::move(task), std::move(done)));
}

// ---- Application --------------------------------------------------------------------------------

Application::Application(std::unique_ptr<Services> services)
    : services_(std::move(services)), executor_(std::make_unique<runtime::Executor>(2)) {
    g_executor = executor_.get();
    appearance_ = services_->read_config().appearance;
    apply_theme();
    runtime_ = std::make_unique<SessionRuntime>(*services_);
    wb_ = std::make_unique<Workbench>(Workbench{.services = *services_, .runtime = *runtime_, .commands = commands_});
    // Construction order: the chat page, the window holding it, then the features registering on it.
    auto* page = session_page();
    window_ = std::make_unique<MainWindow>(*wb_, page);
    build_features();
    wire_chat();
    follow_cwd();
    commands_.install(window_.get());
    // The theme follows the config file (whoever edits it) and the desktop's dark preference.
    services_->config.watch([this, guard = QPointer<QObject>(this)](const settings::Config& c) {
        post(guard.data(), [this, appearance = c.appearance] {
            if (appearance == appearance_) return;
            appearance_ = appearance;
            apply_theme();
        });
    });
    watch_desktop(this, [this] { if (appearance_.theme == "system") apply_theme(); });
}

Application::~Application() {
    services_->config.watch([](const settings::Config&) {});
    runtime_->shutdown();
    // The hub outlives the Surfaces screen; stop it once nothing shows its surfaces.
    auto hub = wb_->surfaces ? wb_->surfaces->hub() : nullptr;
    window_.reset();
    for (auto& w : loose_)
        if (w && !w->parent()) delete w.data();
    if (hub) hub->shutdown();
    services_->mcp->shutdown();
    executor_->stop();
    g_executor = nullptr;
}

QWidget* Application::session_page() {
    auto* page = new QWidget;
    auto* box = column(page, Size::xs, Size::xs);
    box->setContentsMargins(0, 0, 0, 0);
    auto* transcript = new Transcript;
    wb_->transcript = transcript;
    box->addWidget(transcript, 1);
    box->addWidget(new Composer(*wb_));
    new Decisions(*wb_);
    wb_->decisions->setParent(page);
    transcript->decision_card = [this](const core::Dom& dom, core::NodeId id) { return wb_->decisions->card(dom, id); };
    connect(transcript, &Transcript::rewindRequested, this, [this](core::NodeId message) {
        if (const auto& id = runtime_->active_id(); id && wb_->sessions) wb_->sessions->rewind(std::string(id->as_str()), message);
    });
    return page;
}

void Application::build_features() {
    auto& wb = *wb_;
    new Sessions(wb);
    wb.sessions->setParent(window_.get());
    // The p2p node opens with the app, after the sessions and decisions it serves.
    loose_.emplace_back(new Peers(wb));
    new Tools(wb);
    wb.terminals = new Terminals(&wb.tools->remote());
    wb.terminals->set_cwd(runtime_->cwd());
    window_->add_tab(QStringLiteral("terminal"), QStringLiteral("Terminal"), Icon::Terminal, wb.terminals, true);
    diff_ = new DiffPane;
    files_ = new FilesPane;
    window_->add_tab(QStringLiteral("diff"), QStringLiteral("Changes"), Icon::GitCompare, diff_, true);
    window_->add_tab(QStringLiteral("files"), QStringLiteral("Files"), Icon::Files, files_, true);
    connect(diff_, &DiffPane::openFile, this, [this](const QString&) { window_->open_tab(QStringLiteral("files")); });
    for (QWidget* w : {static_cast<QWidget*>(new Projects(wb)), static_cast<QWidget*>(new SettingsHost(wb)),
                       static_cast<QWidget*>(new Surfaces(wb)), static_cast<QWidget*>(new SandboxTab(wb))})
        loose_.emplace_back(w);
    start_usage(wb);
}

void Application::wire_chat() {
    connect(runtime_.get(), &SessionRuntime::sessionEvent, this, [this](const SessionEvent& e) {
        using K = SessionEvent::Kind;
        const auto* active = runtime_->active();
        const bool shown = active && e.id && active->id == *e.id;
        if (e.kind == K::Activated) wb_->transcript->load(active ? active->dom : core::Dom{});
        else if (e.kind == K::Loaded && shown) wb_->transcript->load(active->dom);
        else if (e.kind == K::Patch && shown && e.patch) wb_->transcript->apply(active->dom, *e.patch);
        else if (e.kind == K::TurnEnded || e.kind == K::Started) diff_->refresh(runtime_->cwd()), files_->refresh();
    });
}

void Application::follow_cwd() {
    auto follow = [this] {
        const auto& cwd = runtime_->cwd();
        files_->set_root(cwd);
        diff_->refresh(cwd);
        wb_->terminals->set_cwd(cwd);
    };
    connect(runtime_.get(), &SessionRuntime::cwdChanged, this, follow);
    follow();
}

void Application::apply_theme() {
    auto [t, problems] = load_theme(appearance_, desktop_dark().value_or(true));
    apply(*qApp, std::move(t));
    if (problems.empty()) return;
    QStringList all;
    for (const auto& p : problems) all << qs(p);
    notify(QStringLiteral("Theme: %1").arg(all.join(QStringLiteral("; "))));
}

void Application::show() {
    window_->show();
    QStringList all;
    for (const auto& w : services_->warnings) all << qs(w);
    if (!all.isEmpty()) notify(all.join(QStringLiteral("; ")));
}

// ---- entry --------------------------------------------------------------------------------------

int run_app(int& argc, char** argv) {
    QApplication qt(argc, argv);
    QApplication::setApplicationName(QStringLiteral("Loa"));
    // Qt strips its own options (`-platform`, …); the first positional argument left is the folder.
    std::optional<std::string> folder;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--help" || a == "-h") return std::fputs(USAGE.data(), stdout), 0;
        if (a.starts_with('-')) return std::fprintf(stderr, "loa-qt: unknown option %s\n%s", argv[i], USAGE.data()), 2;
        if (!folder) folder = std::string(a);
    }
    auto services = Services::load(std::move(folder));
    if (!services) {
        std::fprintf(stderr, "loa-qt: %s\n", services.error().to_string().c_str());
        return 1;
    }
    Application app(std::move(*services));
    app.show();
    return QApplication::exec();
}

} // namespace loa::ui
