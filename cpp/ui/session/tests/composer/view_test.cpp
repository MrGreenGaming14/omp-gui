// The composer view renders the state and reports input as Messages (offscreen).

#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>

#include "loa/ui/kit/qt.hpp"
#include "loa/ui/session/composer/view.hpp"
#include "support.hpp"

using namespace composer_test;

namespace {

QApplication& app() {
    static int argc = 1;
    static char name[] = "loa_ui_session_tests";
    static char* argv[] = {name, nullptr};
    static auto* a = new QApplication(argc, argv);
    return *a;
}

// A view wired to `state`: every message updates it and re-renders, as the app does.
struct Harness {
    State state;
    ComposerView view;
    std::vector<Message> seen;
    std::vector<Intent> intents;

    Harness() {
        QObject::connect(&view, &ComposerView::message, [this](const Message& m) {
            seen.push_back(m);
            auto [task, event] = state.update(m);
            if (event) intents.push_back(*event);
            view.render(state);
            view.apply(task);
        });
    }
    void render() {
        view.render(state);
        QApplication::processEvents();
    }
    void key(int key, Qt::KeyboardModifiers mods = Qt::NoModifier, const QString& text = {}) {
        QKeyEvent press(QEvent::KeyPress, key, mods, text);
        QApplication::sendEvent(view.editor(), &press);
    }
    void type(const QString& text) {
        for (const auto c : text) key(0, Qt::NoModifier, QString(c));
    }
};

template <class W> W* find(QWidget& root, const QString& text) {
    for (auto* w : root.findChildren<W*>())
        if ((w->objectName() == text || w->accessibleName() == text) && w->isVisibleTo(&root)) return w;
    return nullptr;
}

bool shows_text(QWidget& root, const QString& text) {
    for (auto* l : root.findChildren<QLabel*>())
        if (l->text().contains(text) && l->isVisibleTo(&root)) return true;
    return false;
}

} // namespace

TEST_CASE("typing, undo and send run through the state") {
    app();
    Harness h;
    h.render();
    h.view.show();
    h.type("hello world");
    CHECK(h.state.text() == "hello world");
    CHECK(h.view.editor()->toPlainText() == "hello world");
    h.key(Qt::Key_Z, Qt::ControlModifier, "z");
    CHECK(h.state.text() == "hello ");
    h.key(Qt::Key_Return, Qt::ShiftModifier);
    h.type("x");
    CHECK(h.view.editor()->toPlainText() == "hello \nx");
    auto* send = find<QPushButton>(h.view, "composer send");
    REQUIRE(send);
    CHECK(send->isEnabled());
    send->click();
    QApplication::processEvents();
    REQUIRE(h.intents.size() == 1);
    CHECK(std::get<intent::Submit>(h.intents[0]).prompt.text == "hello \nx");
    CHECK(h.view.editor()->toPlainText().isEmpty());
    CHECK_MESSAGE(find<QPushButton>(h.view, "composer stop"), "the stop button shows while the send starts");
}

TEST_CASE("the slash popup opens, filters and dismisses") {
    app();
    Harness h;
    h.state.set_commands({Command{"review", "review it"}, Command{"rewind", "go back"}, Command{"compact", "squash"}});
    h.render();
    h.view.show();
    QApplication::processEvents();
    const auto bar_at = find<QWidget>(h.view, "composer bar")->mapTo(&h.view, QPoint());
    h.type("/re");
    QApplication::processEvents();
    CHECK_MESSAGE(find<QWidget>(h.view, "composer bar")->mapTo(&h.view, QPoint()) == bar_at,
                  "the popup floats over the page instead of pushing the bar down");
    auto* popup = find<QWidget>(h.view, "composer popup");
    REQUIRE(popup);
    CHECK(shows_text(*popup, "/review"));
    CHECK(shows_text(*popup, "/rewind"));
    CHECK_FALSE(shows_text(*popup, "/compact"));
    h.key(Qt::Key_Escape);
    QApplication::processEvents();
    CHECK(find<QWidget>(h.view, "composer popup") == nullptr);
    CHECK(h.state.popup_kind() == std::nullopt);
}

TEST_CASE("queued messages, image cards and the working indicator render") {
    app();
    Harness h;
    h.type("first");
    h.render();
    (void)h.state.update(msg::Submit{});
    h.state.turn_started();
    h.state.set_activity(Activity::working("Reading the config\u2026", 0));
    type_text(h.state, "later");
    (void)h.state.update(msg::Submit{});
    (void)h.state.attach_image(pasted("/nonexistent/one.png", std::pair{10u, 20u}));
    h.render();
    h.view.show();
    QApplication::processEvents();
    CHECK(find<QWidget>(h.view, "composer queue"));
    auto* queued = find<QLineEdit>(h.view, "Queued message");
    REQUIRE(queued);
    CHECK(queued->text() == "later");
    CHECK(find<QWidget>(h.view, "Image #1"));
    CHECK(shows_text(h.view, "10x20"));
    CHECK(find<QWidget>(h.view, "composer working"));
    CHECK(shows_text(h.view, "esc to interrupt"));
    auto* remove = find<QPushButton>(h.view, "Remove image");
    REQUIRE(remove);
    remove->click();
    QApplication::processEvents();
    CHECK(h.state.images().front().shown == false);
    CHECK(find<QWidget>(h.view, "Image #1") == nullptr);
    auto* drop = find<QPushButton>(h.view, QString::fromUtf8(REMOVE_QUEUED_LABEL.data(), REMOVE_QUEUED_LABEL.size()));
    REQUIRE(drop);
    drop->click();
    QApplication::processEvents();
    CHECK(h.state.queue().empty());
    CHECK(find<QWidget>(h.view, "composer queue") == nullptr);
}

TEST_CASE("a picker chip opens its menu and picks") {
    app();
    Harness h;
    h.state.set_efforts({"low", "high"}, "low");
    h.state.set_access({AccessOption{"ask", "Ask", "asks first"}, AccessOption{"full", "Full", "never asks"}}, "ask");
    h.render();
    h.view.resize(800, 400);
    h.view.show();
    auto* chip = find<QPushButton>(h.view, "permissions picker");
    REQUIRE(chip);
    chip->click();
    QApplication::processEvents();
    CHECK(h.state.open_picker() == PickerId::Access);
    QPushButton* full = nullptr;
    for (auto* b : h.view.window()->findChildren<QPushButton*>())
        if (b->accessibleName().contains("Full") || b->text().contains("Full")) full = b;
    REQUIRE(full);
    full->click();
    QApplication::processEvents();
    REQUIRE_FALSE(h.intents.empty());
    CHECK(h.intents.back() == Intent{intent::AccessChanged{"full"}});
    CHECK(h.state.open_picker() == std::nullopt);
}

// The view half of `unsupported_harness_cannot_pick_or_open_rules`: the disabled workflow chip
// and Rules button still show.
TEST_CASE("an unsupported harness still shows Rules and the workflow, disabled") {
    app();
    Harness h;
    const std::vector<WorkflowOption> options{
        {"DEEP", "Deep", loa::view::session::composer::WorkflowKind::HandWritten, true},
        {"REVIEW", "Review", loa::view::session::composer::WorkflowKind::Managed, false},
    };
    h.state.set_workflows(options, false);
    h.view.resize(800, 400);
    h.render();
    h.view.show();
    QApplication::processEvents();
    auto* rules = find<QPushButton>(h.view, "Rules");
    REQUIRE(rules);
    CHECK_FALSE(rules->isEnabled());
    CHECK(shows_text(h.view, "Deep"));
    QPushButton* chip = nullptr;
    for (auto* b : h.view.findChildren<QPushButton*>())
        for (const auto* l : b->findChildren<QLabel*>())
            if (l->text() == "Deep" && b->isVisibleTo(&h.view)) chip = b;
    REQUIRE_MESSAGE(chip, "the workflow chip shows");
    CHECK_FALSE(chip->isEnabled());
    rules->click();
    chip->click();
    QApplication::processEvents();
    CHECK(h.intents.empty());
    CHECK(h.state.open_picker() == std::nullopt);
}

// The effort card's slider survives re-renders mid-drag: it previews locally and reports the
// level on release, which picks it.
TEST_CASE("the effort slider picks the level released on") {
    app();
    Harness h;
    h.state.set_efforts({"low", "medium", "high"}, "low");
    h.view.resize(800, 400);
    h.render();
    h.view.show();
    h.state.update(msg::Toggle{PickerId::Effort});
    h.render();
    QApplication::processEvents();
    auto* slider = find<QWidget>(*h.view.window(), "Effort level");
    REQUIRE(slider);
    const QPointF end(slider->width() - 1, slider->height() / 2.0);
    QMouseEvent press(QEvent::MouseButtonPress, end, slider->mapToGlobal(end), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(slider, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, end, slider->mapToGlobal(end), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(slider, &release);
    CHECK(h.state.efforts().second == std::optional<std::string>("high"));
}

// Rust keeps an unavailable option's label at full colour; only its detail is muted.
TEST_CASE("an unavailable harness row keeps its label at full colour") {
    app();
    loa::ui::kit::qt::apply_active_theme();
    Harness h;
    h.state.set_harnesses({{"omp", "omp", true, "19.2.1"}, {"claude-code", "Claude Code", false, "`claude` not found"}}, "omp");
    h.view.resize(800, 500);
    h.render();
    h.view.show();
    h.state.update(msg::Toggle{PickerId::Harness});
    h.render();
    QApplication::processEvents();
    const QImage shot = h.view.grab().toImage();
    auto brightest = [&](const QString& text) {
        QLabel* label = nullptr;
        for (auto* l : h.view.findChildren<QLabel*>())
            if (l->text() == text && l->isVisibleTo(&h.view)) label = l;
        REQUIRE(label);
        const QRect at(label->mapTo(&h.view, QPoint()), label->size());
        int best = 0;
        for (int y = at.top(); y <= at.bottom(); ++y)
            for (int x = at.left(); x <= at.right(); ++x) best = std::max(best, qGray(shot.pixel(x, y)));
        return best;
    };
    CHECK(std::abs(brightest("Claude Code") - brightest("omp")) < 16);
    CHECK(std::abs(brightest("`claude` not found") - brightest("19.2.1")) < 16);
}
