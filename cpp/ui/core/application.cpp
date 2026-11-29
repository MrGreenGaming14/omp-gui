#include "core/application.hpp"

#include <cstdio>
#include <string_view>

#include <QApplication>
#include <QSysInfo>
#include <QVBoxLayout>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>

#include "core/async.hpp"
#include "core/main_window.hpp"
#include "core/usage.hpp"
#include "kit/theme.hpp"
#include "kit/widgets.hpp"
#include "loa/bus/bus.hpp"
#include "loa/bus/store.hpp"
#include "loa/harness/account_support/opener.hpp"
#include "loa/harness/account_support/process.hpp"
#include "loa/harness/omp/account.hpp"
#include "loa/harness/omp/validate.hpp"
#include "loa/harness/registry/registry.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/settings/models.hpp"
#include "panel/diff.hpp"
#include "panel/tools.hpp"
#include "sandbox/sandbox.hpp"
#include "session/composer.hpp"
#include "session/decisions.hpp"
#include "session/runtime.hpp"
#include "session/sessions.hpp"
#include "session/transcript.hpp"
#include "settings/projects.hpp"
#include "settings/settings.hpp"
#include "surface/surfaces.hpp"
#include "terminal/terminal.hpp"

namespace loa::ui {
namespace {

namespace fs = std::filesystem;
namespace omp = harness::omp;
namespace account_support = harness::account_support;

runtime::Executor* g_executor = nullptr;

// Refuses every peer request: no grants are issued on this node.
class NoGrants final : public bus::Authorize {
  public:
    [[nodiscard]] std::expected<void, bus::Denied> authorize(const bus::SessionId&, const bus::NodeKey&, const core::Draft&,
                                                             const core::Dom&) const override {
        return std::unexpected(bus::Denied{"this node has issued no grants"});
    }
};

constexpr std::string_view USAGE = "usage: loa-qt [folder]\n       loa-qt omp-bridge [args…]\n";

fs::path data_dir() {
    if (auto dir = runtime::fs::data_dir("loa")) return *dir;
    return fs::temp_directory_path() / "loa";
}

// The launch folder when it is a directory, else the temp folder.
fs::path starting_folder(const std::optional<std::string>& arg) {
    std::error_code ec;
    if (arg && fs::is_directory(*arg, ec))
        if (auto canonical = fs::canonical(*arg, ec); !ec) return canonical;
    return fs::temp_directory_path();
}

std::string hostname() {
    auto name = QSysInfo::machineHostName().trimmed().toStdString();
    return name.empty() ? std::string("this device") : name;
}

std::optional<fs::path> configured(const settings::Config& config, std::string_view id) {
    if (auto it = config.harness.executables.find(std::string(id)); it != config.harness.executables.end()) return it->second;
    return std::nullopt;
}

// omp's account backend plus every other harness's account, over the configured executables.
std::shared_ptr<models::Backend> model_backend(const Services& s, const settings::Config& config) {
    omp::OmpLaunch launch;
    if (auto exe = configured(config, models::OMP)) launch.executable = *exe;
    launch.cwd = s.workspace;
    auto rpc = std::make_shared<omp::OmpService>(launch);
    auto opener = std::make_shared<account_support::SystemUrlOpener>();
    std::vector<std::shared_ptr<contracts::HarnessAccount>> accounts;
    for (const auto& factory : harness::factories({s.node_key, s.omp})) {
        if (factory->id() == models::OMP) continue;
        if (auto account = factory->account(configured(config, factory->id()))) accounts.push_back(std::move(account));
    }
    return std::make_shared<models::Backend>(models::Parts{
        .rpc = rpc,
        .omp_account = std::make_shared<omp::OmpAccount>(rpc, opener, launch),
        .files = std::make_shared<omp::OmpLaunch>(launch),
        .validator = std::make_shared<omp::OmpSettingsValidator>(launch.executable,
                                                                 std::make_shared<account_support::AsioProcessRunner>()),
        .opener = opener,
        .harnesses = std::move(accounts),
        .environment = std::make_shared<settings::models::keys::ProcessEnvironment>(),
    });
}

// The projects library's blocking digest call over `small`, run on a private event loop.
projects::Summarize digest_call(std::shared_ptr<const SmallModel> small) {
    return [small](std::optional<std::string> model, const std::string& instructions,
                   const std::string& transcript) -> Result<std::pair<std::string, std::optional<std::string>>> {
        auto [summarizer, name] = small->on(model);
        std::optional<std::expected<std::string, std::string>> out;
        asio::io_context io;
        asio::co_spawn(io, [&]() -> contracts::Awaitable<void> { out = co_await summarizer->summarize(instructions, transcript); },
                       asio::detached);
        io.run();
        if (!out || !*out) return fail(Errc::io, out ? out->error() : std::string("the small model gave no answer"));
        return std::pair{std::move(**out), std::move(name)};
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

// ---- PeerAccess, SmallModel ---------------------------------------------------------------------

PeerAccess::PeerAccess() : inner_(std::make_shared<NoGrants>()) {}

void PeerAccess::set(std::shared_ptr<const bus::Authorize> authorize) {
    std::unique_lock lock(mutex_);
    inner_ = std::move(authorize);
}

std::expected<void, bus::Denied> PeerAccess::authorize(const bus::SessionId& session, const bus::NodeKey& requester,
                                                      const core::Draft& draft, const core::Dom& dom) const {
    std::shared_ptr<const bus::Authorize> inner;
    {
        std::shared_lock lock(mutex_);
        inner = inner_;
    }
    return inner->authorize(session, requester, draft, dom);
}

std::pair<std::shared_ptr<const contracts::Summarizer>, std::optional<std::string>> SmallModel::on(
    std::optional<std::string_view> model) const {
    std::string picked(base_.pick(model));
    std::string name = picked;
    while (name.starts_with('@')) name.erase(0, 1);
    return {std::make_shared<omp::OneShot>(omp::OneShot(base_).with_model(std::move(picked))), std::move(name)};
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
    const auto grants_path = data / trust::GRANTS_FILE;
    auto grants = trust::GrantStore::open(grants_path);
    if (!grants) return fail(Errc::io, "Can't open the grant store " + grants_path.string() + ": " + grants.error().to_string());
    s->grants = std::make_shared<trust::GrantStore>(std::move(*grants));
    s->mcp = std::make_shared<mcp::Manager>(mcp::Manager::make(mcp::Options{}, s->config));
    auto store = bus::Store::make(s->sessions, bus::JournalOptions{});
    if (!store) return fail(Errc::io, "Can't open the session store " + s->sessions.string() + ": " + bus::to_string(store.error()));
    s->library = std::make_shared<session::Library>(std::move(*store), std::make_shared<bus::Bus>(),
                                                    trust::to_bus(s->identity.public_key()), s->peer_access);
    const auto config = s->read_config();
    s->models = model_backend(*s, config);
    // Digests, compaction and the advisor run on omp's `smol` role.
    if (auto exe = configured(config, models::OMP).or_else([] { return runtime::exec::which("omp"); })) {
        s->small = std::make_shared<SmallModel>(omp::OneShot(*exe, s->data));
        s->summarize = digest_call(s->small);
    }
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
    window_.reset();
    for (auto& w : loose_)
        if (w && !w->parent()) delete w.data();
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
    return page;
}

void Application::build_features() {
    auto& wb = *wb_;
    new Sessions(wb);
    wb.sessions->setParent(window_.get());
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
