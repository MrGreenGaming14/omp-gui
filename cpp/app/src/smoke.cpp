#include "loa/ui/app/smoke.hpp"

#include <cstdio>
#include <memory>

#include <QApplication>
#include <QWidget>
#include <QVBoxLayout>

#include "loa/ui/shell/view.hpp"
#include "loa/ui/session/composer/view.hpp"
#include "loa/ui/kit/layout_lint.hpp"

namespace loa::ui::app {

Smoke& Smoke::registry() {
    static Smoke smoke = [] {
        Smoke s;
        s.add("decisions", [] { return decisions_screen(); }, check_decisions_screen);
        s.add("kit", [] { return kit_gallery(); }, check_kit_gallery);
        s.add("composer", [] {
            namespace c = session::composer;
            auto* view = new c::ComposerView;
            c::State state;
            state.set_harnesses({{"omp", "omp", true, std::nullopt}, {"claude", "Claude", true, std::nullopt}}, "omp");
            state.set_models({{"opus", "Claude Opus 5.5", "anthropic", std::nullopt}}, "opus");
            state.set_efforts({"low", "medium", "high"}, "medium");
            state.set_access({{"ask", "Ask", "asks first"}}, "ask");
            state.set_workspace(c::Workspace{"~/omp-gui", "/home/user/omp-gui", "main"});
            state.set_projects({"Example"}, "Example");
            (void)state.set_text("compare");
            (void)state.attach_image(c::pasted("example.png", std::pair{640u, 480u}));
            (void)state.update(c::msg::Submit{});
            state.turn_started();
            state.set_activity(c::Activity::working("Reading the config\u2026", 0));
            (void)state.set_text("queued while it works");
            (void)state.update(c::msg::Submit{});
            (void)state.set_text("please ultrathink");
            view->resize(800, 360);
            view->render(state);
            return view;
        }, [](QWidget& view) {
            if (!view.findChild<QWidget*>(QStringLiteral("loa-composer-editor"))) return std::string("missing editor");
            if (!view.findChild<QWidget*>(QStringLiteral("composer controls"))) return std::string("missing controls");
            if (!view.findChild<QWidget*>(QStringLiteral("composer queue"))) return std::string("missing queue");
            if (!view.findChild<QWidget*>(QStringLiteral("composer working"))) return std::string("missing working indicator");
            if (!view.findChild<QWidget*>(QStringLiteral("composer stop"))) return std::string("missing stop button");
            return std::string();
        });
        // The session's agents panes beside the agent definitions screen of the settings.
        s.add("agents", [] {
            auto* panes = agents_screen();
            if (!panes) return static_cast<QWidget*>(nullptr);
            auto* screen = new QWidget;
            screen->setAccessibleName(QStringLiteral("agents"));
            auto* col = new QVBoxLayout(screen);
            col->addWidget(panes);
            col->addWidget(settings_agents_screen(), 1);
            screen->resize(1200, 1200);
            return screen;
        }, [](QWidget& screen) {
            if (auto e = check_agents_screen(screen); !e.empty()) return e;
            return check_settings_agents_screen(screen);
        });
        s.add("projects", [] { return settings_projects_screen(); }, check_settings_projects_screen);
        s.add("workflows", [] { return settings_workflows_screen(); }, check_settings_workflows_screen);
        s.add("peers", [] { return settings_peers_screen(); }, check_settings_peers_screen);
        s.add("updates", [] { return settings_updates_screen(); }, check_settings_updates_screen);
        s.add("panel", [] { return panel_screen(); }, check_panel_screen);
        s.add("models", [] { return models_screen(); }, check_models_screen);
        s.add("surface", [] { return surface_screen(); }, check_surface_screen);
        s.add("surfaces", [] { return surfaces_area_screen(); }, check_surfaces_area_screen);
        s.add("updater", [] { return updater_area_screen(); }, check_updater_area_screen);
        s.add("terminal", [] { return terminal_screen(); }, check_terminal_screen);
        s.add("transcript", [] { return transcript_screen(); }, check_transcript_screen);
        s.add("tools", [] { return tools_screen(); }, check_tools_screen);
        // The app core's shell: services, runtime and areas over a temporary data directory.
        s.add("shell", [] { return app_shell_screen(); }, check_app_shell_screen);
        // The sessions area's import and export screen over the app core.
        s.add("sessions", [] { return sessions_screen(); }, check_sessions_screen);
        return s;
    }();
    return smoke;
}

void Smoke::add(std::string name, Build build, Check check) {
    screens_.insert_or_assign(std::move(name), Entry{std::move(build), std::move(check)});
}

std::vector<std::string> Smoke::names() const {
    std::vector<std::string> out;
    for (const auto& [name, _] : screens_) out.push_back(name);
    return out;
}

namespace {
// Qt reports a stylesheet it cannot parse only as a warning and then ignores it, which leaves the
// widget unstyled. Smoke runs count those warnings and fail on any.
int g_stylesheet_errors = 0;
QtMessageHandler g_previous_handler = nullptr;
void count_stylesheet_errors(QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
    if (msg.contains(QStringLiteral("Could not parse stylesheet")) || msg.contains(QStringLiteral("Could not parse application stylesheet")))
        ++g_stylesheet_errors;
    if (g_previous_handler) g_previous_handler(type, ctx, msg);
    else std::fprintf(stderr, "%s\n", qPrintable(msg));
}
} // namespace

int Smoke::run(std::string_view screen) const {
    g_stylesheet_errors = 0;
    g_previous_handler = qInstallMessageHandler(count_stylesheet_errors);
    struct Restore {
        ~Restore() { qInstallMessageHandler(g_previous_handler); }
    } restore;
    const auto it = screens_.find(screen);
    if (it == screens_.end()) {
        std::string known;
        for (const auto& n : names()) known += (known.empty() ? "" : ", ") + n;
        std::fprintf(stderr, "loa-qt: unknown smoke screen `%.*s` (known: %s)\n", static_cast<int>(screen.size()), screen.data(),
                     known.c_str());
        return 2;
    }
    std::unique_ptr<QWidget> w(it->second.build ? it->second.build() : nullptr);
    if (!w) {
        std::fprintf(stderr, "loa-qt: smoke screen `%.*s` did not build\n", static_cast<int>(screen.size()), screen.data());
        return 1;
    }
    w->show();
    QApplication::processEvents();
    w->repaint();
    QApplication::processEvents();
    if (it->second.check) {
        if (const auto error = it->second.check(*w); !error.empty()) {
            std::fprintf(stderr, "loa-qt: smoke screen `%.*s` failed: %s\n", static_cast<int>(screen.size()), screen.data(), error.c_str());
            return 1;
        }
    }
    // A check may render new state into the screen. Widgets added to a visible layout are shown by
    // a queued call, so run those first, then the layout passes they post, before measuring.
    QApplication::processEvents();
    QApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    if (const auto problems = kit::layout_problems(*w); !problems.empty()) {
        for (const auto& p : problems)
            std::fprintf(stderr, "loa-qt: smoke screen `%.*s` layout: %s\n", static_cast<int>(screen.size()), screen.data(), p.c_str());
        return 1;
    }
    if (g_stylesheet_errors > 0) {
        std::fprintf(stderr, "loa-qt: smoke screen `%.*s` had %d stylesheet(s) Qt could not parse\n", static_cast<int>(screen.size()),
                     screen.data(), g_stylesheet_errors);
        return 1;
    }
    w->close();
    std::fprintf(stdout, "loa-qt: smoke `%.*s` ok\n", static_cast<int>(screen.size()), screen.data());
    return 0;
}

} // namespace loa::ui::app
