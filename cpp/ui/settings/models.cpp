#include "settings/models.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <tuple>

#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QPointer>
#include <QCompleter>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QTabWidget>
#include <QUrl>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/workbench.hpp"
#include "kit/text.hpp"
#include "kit/widgets.hpp"
#include "loa/core/schema.hpp"
#include "loa/models/service.hpp"
#include "loa/settings/models.hpp"
#include "session/composer.hpp"
#include "session/runtime.hpp"
#include "settings/settings.hpp"

namespace loa::ui {

namespace {

namespace om = loa::settings::omp;
namespace lu = loa::contracts::login;

QString qs(const std::string& s) { return QString::fromStdString(s); }
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }
std::string ss(const QString& s) { return s.trimmed().toStdString(); }

// A margin-less column on `w`.
QVBoxLayout* flush(QWidget* w, Size spacing) {
    auto* box = column(w, Size::s, spacing);
    box->setContentsMargins(0, 0, 0, 0);
    return box;
}

// `items` side by side; the first stretches.
QWidget* hrow(std::initializer_list<QWidget*> items) {
    auto* w = new QWidget;
    auto* l = new QHBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    bool first = true;
    for (auto* i : items) {
        if (!i) continue;
        l->addWidget(i, first ? 1 : 0);
        first = false;
    }
    return w;
}

QLineEdit* line(const QString& text, const QString& placeholder, std::function<void(const QString&)> edited) {
    auto* e = new QLineEdit(text);
    e->setPlaceholderText(placeholder);
    QObject::connect(e, &QLineEdit::textEdited, e, std::move(edited));
    return e;
}

// ---------------------------------------------------------------- sign in

class SignInPage : public QWidget {
  public:
    explicit SignInPage(std::shared_ptr<models::Service> backend) : backend_(std::move(backend)) {
        auto* body = new QWidget;
        rows_ = column(body, Size::m, Size::s);
        auto* root = flush(this, Size::s);
        root->addWidget(section_header(QStringLiteral("Sign in"), {icon_button(Icon::LoaderCircle, QStringLiteral("Read again"), [this] { reload(); })}));
        root->addWidget(scroller(body), 1);
    }

    void reload() {
        rows_->parentWidget()->setEnabled(false);
        async(this, [b = backend_] { return b->providers(); }, [this](std::vector<om::ProviderEntry> providers) {
            rows_->parentWidget()->setEnabled(true);
            const auto present = [&](const om::ProviderKey& k) { return std::ranges::any_of(providers, [&](const auto& e) { return e.key == k; }); };
            std::erase_if(logins_, [&](const auto& p) { return !present(p.first); });
            std::erase_if(outs_, [&](const auto& p) { return !present(p.first) || p.second.phase == SignOut::Phase::Confirm; });
            providers_ = std::move(providers);
            render();
        });
    }

    void update(const om::ProviderKey& key, contracts::LoginUpdate update);

  private:
    struct Login {
        enum class Phase { Starting, Browser, Succeeded, Failed, Cancelled } phase = Phase::Starting;
        QString url, copy_url, instructions, progress, message;
        std::optional<QString> prompt;
        QString placeholder, input;
        [[nodiscard]] bool running() const { return phase == Phase::Starting || phase == Phase::Browser; }
    };
    struct SignOut {
        enum class Phase { Reading, Confirm, Removing, Done } phase = Phase::Reading;
        std::vector<om::Credential> credentials;
        QString message;
        const char* tone = "muted";
    };

    void render();
    QWidget* row(const om::ProviderEntry& entry);
    QWidget* login_part(const om::ProviderKey& key, Login& login);
    QWidget* sign_out_part(const om::ProviderKey& key, SignOut& out);
    void sign_in(const om::ProviderKey& key);
    void sign_out(const om::ProviderKey& key);
    void remove(const om::ProviderKey& key, std::optional<std::int64_t> credential);
    void open_url(const QString& url);
    [[nodiscard]] bool out_open(const om::ProviderKey& key) const {
        auto it = outs_.find(key);
        return it != outs_.end() && it->second.phase != SignOut::Phase::Done;
    }
    [[nodiscard]] bool login_running(const om::ProviderKey& key) const {
        auto it = logins_.find(key);
        return it != logins_.end() && it->second.running();
    }

    std::shared_ptr<models::Service> backend_;
    std::vector<om::ProviderEntry> providers_;
    std::map<om::ProviderKey, Login> logins_;
    std::map<om::ProviderKey, SignOut> outs_;
    QVBoxLayout* rows_ = nullptr;
};

void SignInPage::render() {
    clear(rows_);
    if (providers_.empty()) rows_->addWidget(empty_state(Icon::Shield, QStringLiteral("No providers"), QStringLiteral("omp lists its providers once it runs")));
    QString harness;
    for (const auto& entry : providers_) {
        if (qs(entry.harness_name) != harness) {
            harness = qs(entry.harness_name);
            rows_->addWidget(label(harness, "heading"));
        }
        rows_->addWidget(row(entry));
    }
    rows_->addStretch(1);
}

QWidget* SignInPage::row(const om::ProviderEntry& entry) {
    const auto& key = entry.key;
    auto* content = new QWidget;
    auto* col = flush(content, Size::xs);
    QWidget* status = nullptr;
    std::vector<QWidget*> actions;
    if (const auto* login = std::get_if<om::auth::Login>(&entry.auth)) {
        status = login->signed_in ? label(login->account ? QStringLiteral("Signed in as %1").arg(qs(*login->account)) : QStringLiteral("Signed in"), "caption", "ok")
                                  : label(QStringLiteral("Not signed in"), "caption", "muted");
        const bool busy = login_running(key) || out_open(key);
        actions.push_back(button(QStringLiteral("Sign in"), "secondary", busy ? Callback{} : Callback{[this, key] { sign_in(key); }}));
        if (login->signed_in) actions.push_back(button(QStringLiteral("Sign out"), "ghost", busy ? Callback{} : Callback{[this, key] { sign_out(key); }}));
    } else if (const auto* api = std::get_if<om::auth::ApiKey>(&entry.auth)) {
        status = api->configured_via ? label(QStringLiteral("Key from %1").arg(qs(*api->configured_via)), "caption", "ok")
                                     : label(qs(api->instructions), "caption", "muted");
        static_cast<QLabel*>(status)->setWordWrap(true);
        static_cast<QLabel*>(status)->setTextInteractionFlags(Qt::TextSelectableByMouse);
    } else {
        status = label(qs(std::get<om::auth::Unavailable>(entry.auth).reason), "caption", "muted");
    }
    auto* about = new QWidget;
    auto* about_col = flush(about, Size::xs);
    about_col->addWidget(label(qs(entry.name.empty() ? entry.key.provider : entry.name), "body"));
    about_col->addWidget(status);
    auto* head = hrow({about});
    for (auto* a : actions) head->layout()->addWidget(a);
    col->addWidget(head);
    if (auto it = logins_.find(key); it != logins_.end()) col->addWidget(login_part(key, it->second));
    if (auto it = outs_.find(key); it != outs_.end()) col->addWidget(sign_out_part(key, it->second));
    return card(content);
}

QWidget* SignInPage::login_part(const om::ProviderKey& key, Login& login) {
    auto* w = new QWidget;
    auto* col = flush(w, Size::xs);
    auto dismiss = [this, key] {
        if (!login_running(key)) logins_.erase(key);
        render();
    };
    auto cancel = [this, key] {
        if (!login_running(key)) return;
        logins_[key].phase = Login::Phase::Cancelled;
        backend_->cancel(key);
        render();
    };
    using P = Login::Phase;
    switch (login.phase) {
    case P::Starting:
        col->addWidget(label(login.progress.isEmpty() ? QStringLiteral("Starting the sign in\u2026") : login.progress, "caption", "muted"));
        col->addWidget(hrow({new QWidget, button(QStringLiteral("Cancel"), "ghost", cancel)}));
        break;
    case P::Browser: {
        if (!login.instructions.isEmpty()) col->addWidget(label(login.instructions, "caption"));
        auto* url = label(login.url, "mono", "muted");
        url->setWordWrap(true);
        url->setTextInteractionFlags(Qt::TextSelectableByMouse);
        col->addWidget(url);
        if (!login.progress.isEmpty()) col->addWidget(label(login.progress, "caption", "muted"));
        const auto open = login.url, copy = login.copy_url;
        col->addWidget(hrow({new QWidget, button(QStringLiteral("Open browser"), "primary", [this, open] { open_url(open); }),
                             button(QStringLiteral("Copy URL"), "secondary", [copy] { QGuiApplication::clipboard()->setText(copy); }),
                             button(QStringLiteral("Cancel"), "ghost", cancel)}));
        if (login.prompt) {
            col->addWidget(label(*login.prompt, "caption"));
            auto* input = line(login.input, login.placeholder, [this, key](const QString& t) { logins_[key].input = t; });
            auto submit = [this, key] {
                auto& l = logins_[key];
                if (!l.prompt || l.input.trimmed().isEmpty()) return;
                backend_->submit_input(key, l.input.toStdString());
                l.prompt.reset();
                l.input.clear();
                render();
            };
            QObject::connect(input, &QLineEdit::returnPressed, input, submit);
            col->addWidget(hrow({input, button(QStringLiteral("Submit"), "primary", submit)}));
        }
        break;
    }
    case P::Succeeded:
    case P::Failed:
    case P::Cancelled: {
        const char* tone = login.phase == P::Succeeded ? "ok" : login.phase == P::Failed ? "danger" : "muted";
        col->addWidget(hrow({label(login.message, "caption", tone), button(QStringLiteral("Dismiss"), "ghost", dismiss)}));
        break;
    }
    }
    return w;
}

QWidget* SignInPage::sign_out_part(const om::ProviderKey& key, SignOut& out) {
    auto* w = new QWidget;
    auto* col = flush(w, Size::xs);
    auto cancel = [this, key] {
        if (auto it = outs_.find(key); it != outs_.end() && it->second.phase != SignOut::Phase::Removing) outs_.erase(it);
        render();
    };
    switch (out.phase) {
    case SignOut::Phase::Reading:
        col->addWidget(hrow({label(QStringLiteral("Reading the stored sign ins\u2026"), "caption", "muted"), button(QStringLiteral("Cancel"), "ghost", cancel)}));
        break;
    case SignOut::Phase::Confirm:
        col->addWidget(label(QStringLiteral("Remove which sign in?"), "caption"));
        for (const auto& c : out.credentials) {
            auto* about = new QWidget;
            auto* ac = flush(about, Size::xs);
            ac->addWidget(label(qs(c.label), "body"));
            ac->addWidget(label(qs(c.detail), "caption", "muted"));
            col->addWidget(hrow({about, c.active ? label(QStringLiteral("In use"), "caption", "ok") : nullptr,
                                 button(QStringLiteral("Remove"), "danger", [this, key, id = c.id] { remove(key, id); })}));
        }
        col->addWidget(hrow({new QWidget, button(QStringLiteral("Cancel"), "ghost", cancel)}));
        break;
    case SignOut::Phase::Removing:
        col->addWidget(label(QStringLiteral("Signing out\u2026"), "caption", "muted"));
        break;
    case SignOut::Phase::Done:
        col->addWidget(hrow({label(out.message, "caption", out.tone), button(QStringLiteral("Dismiss"), "ghost", cancel)}));
        break;
    }
    return w;
}

void SignInPage::sign_in(const om::ProviderKey& key) {
    if (login_running(key) || out_open(key)) return;
    outs_.erase(key);
    logins_[key] = Login{};
    // Updates arrive on the login's thread; each is posted here (dropped once the page is gone).
    backend_->login(key, [page = QPointer<SignInPage>(this), key](contracts::LoginUpdate u) {
        post(page.data(), [page, key, u = std::move(u)]() mutable {
            if (page) page->update(key, std::move(u));
        });
    });
    render();
}

void SignInPage::update(const om::ProviderKey& key, contracts::LoginUpdate update) {
    auto it = logins_.find(key);
    if (it == logins_.end() || !it->second.running()) return;
    auto& l = it->second;
    std::visit(
        [&](auto&& u) {
            using T = std::decay_t<decltype(u)>;
            if constexpr (std::is_same_v<T, lu::Url>) {
                l.phase = Login::Phase::Browser;
                l.url = qs(u.url);
                l.copy_url = qs(u.launch_url.value_or(u.url));
                l.instructions = u.instructions ? qs(*u.instructions) : QString();
            } else if constexpr (std::is_same_v<T, lu::Progress>) {
                l.progress = qs(u.text);
            } else if constexpr (std::is_same_v<T, lu::Prompt>) {
                // The user cannot have a code before visiting the URL.
                if (l.phase != Login::Phase::Browser) return;
                l.prompt = qs(u.message);
                l.placeholder = u.placeholder ? qs(*u.placeholder) : QString();
            } else if constexpr (std::is_same_v<T, lu::Succeeded>) {
                l.phase = Login::Phase::Succeeded;
                l.message = u.account ? QStringLiteral("Signed in as %1").arg(qs(*u.account)) : QStringLiteral("Signed in");
                for (auto& e : providers_)
                    if (e.key == key && std::holds_alternative<om::auth::Login>(e.auth)) e.auth = om::auth::Login{true, u.account};
            } else if constexpr (std::is_same_v<T, lu::Failed>) {
                l.phase = Login::Phase::Failed;
                l.message = QStringLiteral("Sign in failed: %1").arg(qs(u.reason));
            } else {
                l.phase = Login::Phase::Cancelled;
                l.message = QStringLiteral("Sign in cancelled");
            }
        },
        std::move(update));
    render();
}

void SignInPage::sign_out(const om::ProviderKey& key) {
    if (login_running(key) || out_open(key)) return;
    logins_.erase(key);
    outs_[key] = SignOut{};
    async(this, [b = backend_, key] { return b->credentials(key); }, [this, key](Result<std::vector<om::Credential>> result) {
        auto it = outs_.find(key);
        if (it == outs_.end() || it->second.phase != SignOut::Phase::Reading) return;
        auto& s = it->second;
        if (!result) s = {SignOut::Phase::Done, {}, QStringLiteral("Can't read the stored sign ins: %1").arg(qs(result.error().msg)), "danger"};
        else if (result->empty()) s = {SignOut::Phase::Done, {}, QStringLiteral("No stored sign in to remove"), "muted"};
        else s = {SignOut::Phase::Confirm, std::move(*result), {}, "muted"};
        render();
    });
    render();
}

void SignInPage::remove(const om::ProviderKey& key, std::optional<std::int64_t> credential) {
    outs_[key] = SignOut{SignOut::Phase::Removing};
    async(this, [b = backend_, key, credential] { return b->sign_out(key, credential); }, [this, key](Result<std::optional<std::string>> result) {
        auto it = outs_.find(key);
        if (it == outs_.end() || it->second.phase != SignOut::Phase::Removing) return;
        auto& s = it->second;
        if (!result) s = {SignOut::Phase::Done, {}, QStringLiteral("Sign out failed: %1").arg(qs(result.error().msg)), "danger"};
        else if (!*result) s = {SignOut::Phase::Done, {}, QStringLiteral("Sign in removed"), "ok"};
        else s = {SignOut::Phase::Done, {}, QStringLiteral("Sign in removed; still signed in through %1").arg(qs(**result)), "warn"};
        reload();
    });
    render();
}

void SignInPage::open_url(const QString& url) {
    // Only a URL a running login reported opens.
    const bool known = std::ranges::any_of(logins_, [&](const auto& p) { return p.second.phase == Login::Phase::Browser && p.second.url == url; });
    if (!known) return;
    if (auto opened = backend_->open_url(url.toStdString()); !opened)
        notify(QStringLiteral("The browser did not open (%1); copy the URL instead").arg(qs(opened.error().msg)));
}

// ---------------------------------------------------------------- role picker

// Which model each omp role runs: pick a role, then a model of omp's catalog.
class RolesPage : public QWidget {
  public:
    explicit RolesPage(std::shared_ptr<models::Service> backend) : backend_(std::move(backend)) {
        role_ = new QComboBox;
        role_->setEditable(true);
        for (auto r : om::CHAT_ROLES) role_->addItem(qs(r));
        for (auto r : om::KIND_ROLES) role_->addItem(qs(r));
        search_ = line({}, QStringLiteral("Search models, providers, roles"), [this](const QString&) { refilter(); });
        list_ = new QListWidget;
        current_ = label({}, "caption", "muted");
        auto* root = flush(this, Size::s);
        root->addWidget(section_header(QStringLiteral("Role models"), {icon_button(Icon::LoaderCircle, QStringLiteral("Read again"), [this] { reload(); })}));
        root->addWidget(hrow({label(QStringLiteral("Role"), "label"), role_}));
        root->addWidget(current_);
        root->addWidget(search_);
        root->addWidget(list_, 1);
        root->addWidget(hrow({new QWidget, button(QStringLiteral("Use for role"), "primary", [this] { assign(); })}));
        QObject::connect(role_, &QComboBox::currentTextChanged, this, [this] { refilter(); });
        QObject::connect(list_, &QListWidget::itemActivated, this, [this] { assign(); });
        QObject::connect(search_, &QLineEdit::returnPressed, this, [this] { assign(); });
    }

    void reload() {
        list_->setEnabled(false);
        async(this, [b = backend_] { return b->catalog(); }, [this](Result<om::Catalog> result) {
            list_->setEnabled(true);
            if (!result) {
                report(u"Model catalog", result.error());
                return;
            }
            catalog_ = std::move(*result);
            hay_.clear();
            for (const auto& m : catalog_.models) {
                QString h = qs(m.model.provider + " " + m.provider_name + " " + m.model.id + " " + m.name);
                for (const auto& r : catalog_.roles)
                    if (r.model == m.model) h += " " + qs(r.role);
                hay_ << h;
            }
            refilter();
        });
    }

  private:
    [[nodiscard]] std::optional<om::ModelRef> assigned(const std::string& role) const {
        for (const auto& r : catalog_.roles)
            if (r.role == role) return r.model;
        return std::nullopt;
    }

    void refilter() {
        const auto role = ss(role_->currentText());
        const auto now = assigned(role);
        current_->setText(now ? QStringLiteral("%1 runs %2").arg(qs(role), qs(now->selector())) : QStringLiteral("%1 has no model").arg(qs(role)));
        list_->clear();
        auto order = search_->text().trimmed().isEmpty() ? std::vector<int>{} : fuzzy_filter(search_->text(), hay_, static_cast<int>(hay_.size()));
        if (search_->text().trimmed().isEmpty())
            for (int i = 0; i < hay_.size(); ++i) order.push_back(i);
        for (int i : order) {
            const auto& m = catalog_.models[static_cast<std::size_t>(i)];
            QStringList roles;
            for (const auto& r : catalog_.roles)
                if (r.model == m.model) roles << qs(r.role);
            const auto provider = qs(m.provider_name.empty() ? m.model.provider : m.provider_name);
            auto text = QStringLiteral("%1 \u00b7 %2").arg(provider, qs(m.name.empty() ? m.model.id : m.name));
            if (!roles.isEmpty()) text += QStringLiteral("  [%1]").arg(roles.join(QStringLiteral(", ")));
            auto* item = new QListWidgetItem(text, list_);
            item->setData(Qt::UserRole, i);
            item->setToolTip(qs(m.model.selector()));
            if (now && m.model == *now) list_->setCurrentItem(item);
        }
        if (!list_->currentItem() && list_->count() > 0) list_->setCurrentRow(0);
    }

    void assign() {
        const auto* item = list_->currentItem();
        const auto role = ss(role_->currentText());
        if (!item || role.empty()) return;
        if (auto valid = om::validate_role_name(role); !valid) return report(u"Role", valid.error());
        auto model = catalog_.models[static_cast<std::size_t>(item->data(Qt::UserRole).toInt())].model;
        async(this, [b = backend_, role, model] { return b->assign_role(role, model); }, [this, role, model](Result<> result) {
            if (!result) return report(u"Role model", result.error());
            notify(QStringLiteral("%1 now runs %2").arg(qs(role), qs(model.selector())));
            reload();
        });
    }

    std::shared_ptr<models::Service> backend_;
    om::Catalog catalog_;
    QStringList hay_;
    QComboBox* role_;
    QLineEdit* search_;
    QListWidget* list_;
    QLabel* current_;
};

// ---------------------------------------------------------------- model settings

// The override field `key` as typed: text, a count or a flag; empty leaves it unset.
std::expected<std::optional<om::FieldValue>, QString> parse_override(om::OverrideKey key, const QString& raw) {
    const auto text = raw.trimmed();
    if (text.isEmpty()) return std::nullopt;
    switch (key) {
    case om::OverrideKey::ContextWindow:
    case om::OverrideKey::MaxContextWindow:
    case om::OverrideKey::MaxTokens: {
        bool ok = false;
        const auto n = text.toLongLong(&ok);
        if (!ok || n <= 0) return std::unexpected(QStringLiteral("a positive whole number"));
        return om::FieldValue{static_cast<std::int64_t>(n)};
    }
    case om::OverrideKey::Reasoning:
    case om::OverrideKey::PreferWebsockets:
        if (text == u"true") return om::FieldValue{true};
        if (text == u"false") return om::FieldValue{false};
        return std::unexpected(QStringLiteral("true or false"));
    default: return om::FieldValue{text.toStdString()};
    }
}

QString field_text(const om::FieldValue& v) {
    return std::visit(
        [](const auto& x) -> QString {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::string>) return qs(x);
            else if constexpr (std::is_same_v<T, bool>) return x ? QStringLiteral("true") : QStringLiteral("false");
            else return QString::number(x);
        },
        v);
}

class SettingsPage : public QWidget {
  public:
    explicit SettingsPage(std::shared_ptr<models::Service> backend) : backend_(std::move(backend)) {
        auto* body = new QWidget;
        rows_ = column(body, Size::m, Size::m);
        errors_ = label({}, "caption", "danger");
        errors_->setWordWrap(true);
        auto* root = flush(this, Size::s);
        root->addWidget(section_header(QStringLiteral("Model settings"),
                                       {button(QStringLiteral("Revert"), "ghost", [this] { revert(); }),
                                        button(QStringLiteral("Save"), "primary", [this] { save(); })}));
        root->addWidget(errors_);
        root->addWidget(scroller(body), 1);
    }

    // Reads omp's settings unless unsaved edits are shown.
    void reload(bool force = false) {
        if (loaded_ && !force && dirty()) return;
        async(this, [b = backend_] { return b->load_settings(); }, [this](Result<models::SettingsLoad> result) {
            if (!result) {
                errors_->setText(QStringLiteral("Can't read omp's model settings: %1").arg(qs(result.error().msg)));
                return;
            }
            loaded_ = true;
            base_ = result->settings;
            known_.clear();
            for (const auto& k : result->known_models) known_ << qs(k);
            revert();
        });
    }

  private:
    using OverrideText = std::array<QString, om::OVERRIDE_FIELDS.size()>;

    [[nodiscard]] bool dirty() const {
        auto now = draft();
        return !now || !(*now == base_);
    }
    void revert();
    void render();
    QWidget* roles_card();
    QWidget* models_card();
    QWidget* providers_card();
    QWidget* overrides_card();
    QWidget* custom_card();
    QWidget* harnesses_card();
    [[nodiscard]] std::expected<om::ModelSettings, QStringList> draft() const;
    void save();
    QCompleter* completer() {
        auto* c = new QCompleter(known_, this);
        c->setCaseSensitivity(Qt::CaseInsensitive);
        c->setFilterMode(Qt::MatchContains);
        return c;
    }

    std::shared_ptr<models::Service> backend_;
    bool loaded_ = false;
    om::ModelSettings base_, edit_;
    // Overrides as typed, parallel to `edit_.overrides`.
    std::vector<OverrideText> overrides_;
    QStringList known_;
    QVBoxLayout* rows_;
    QLabel* errors_;
};

void SettingsPage::revert() {
    edit_ = base_;
    overrides_.clear();
    for (const auto& o : edit_.overrides) {
        OverrideText text;
        for (const auto& f : o.fields)
            for (std::size_t i = 0; i < om::OVERRIDE_FIELDS.size(); ++i)
                if (om::names(om::OverrideKey{})[static_cast<std::size_t>(om::OVERRIDE_FIELDS[i])] == f.key) text[i] = field_text(f.value);
        overrides_.push_back(text);
    }
    errors_->clear();
    render();
}

void SettingsPage::render() {
    clear(rows_);
    if (!loaded_) {
        rows_->addWidget(empty_state(Icon::SlidersHorizontal, QStringLiteral("Reading omp's settings\u2026"), {}));
        return;
    }
    for (auto* c : {roles_card(), models_card(), providers_card(), overrides_card(), custom_card(), harnesses_card()})
        if (c) rows_->addWidget(c);
    rows_->addStretch(1);
}

QWidget* SettingsPage::roles_card() {
    auto* w = new QWidget;
    auto* col = flush(w, Size::s);
    col->addWidget(label(QStringLiteral("Model roles"), "heading"));
    col->addWidget(label(QStringLiteral("The first model runs the role; the rest are its fallbacks in order."), "caption", "muted"));
    for (std::size_t i = 0; i < edit_.roles.size(); ++i) {
        auto& role = edit_.roles[i];
        auto* name = line(qs(role.role), QStringLiteral("Role"), [this, i](const QString& t) { edit_.roles[i].role = ss(t); });
        col->addWidget(hrow({name, icon_button(Icon::X, QStringLiteral("Remove role"), [this, i] {
                                 edit_.roles.erase(edit_.roles.begin() + static_cast<std::ptrdiff_t>(i));
                                 render();
                             })}));
        auto* chain = new ListEditor(QStringLiteral("Add a model or @role"));
        QStringList items;
        for (const auto& c : role.chain) items << qs(c);
        chain->set_items(items);
        if (auto* input = chain->findChild<QLineEdit*>()) input->setCompleter(completer());
        QObject::connect(chain, &ListEditor::changed, this, [this, i](const QStringList& now) {
            edit_.roles[i].chain.clear();
            for (const auto& s : now) edit_.roles[i].chain.push_back(ss(s));
        });
        col->addWidget(chain);
    }
    auto* add = line({}, QStringLiteral("New role"), [](const QString&) {});
    auto add_role = [this, add] {
        const auto name = ss(add->text());
        if (auto valid = om::validate_role_name(name); !valid) return report(u"Role", valid.error());
        if (std::ranges::any_of(edit_.roles, [&](const auto& r) { return r.role == name; })) return notify(QStringLiteral("That role exists"));
        edit_.roles.push_back({name, {}});
        render();
    };
    QObject::connect(add, &QLineEdit::returnPressed, add, add_role);
    col->addWidget(hrow({add, button(QStringLiteral("Add role"), "secondary", add_role)}));
    return card(w);
}

QWidget* SettingsPage::models_card() {
    if (edit_.models.empty()) return nullptr;
    auto* w = new QWidget;
    auto* col = flush(w, Size::xs);
    col->addWidget(label(QStringLiteral("Enabled models"), "heading"));
    col->addWidget(label(QStringLiteral("Models omp offers when it cycles models."), "caption", "muted"));
    for (std::size_t i = 0; i < edit_.models.size(); ++i) {
        auto* box = new QCheckBox(qs(edit_.models[i].selector));
        box->setChecked(edit_.models[i].enabled);
        QObject::connect(box, &QCheckBox::toggled, this, [this, i](bool on) { edit_.models[i].enabled = on; });
        col->addWidget(box);
    }
    return card(w);
}

QWidget* SettingsPage::providers_card() {
    if (edit_.providers.empty()) return nullptr;
    auto* w = new QWidget;
    auto* col = flush(w, Size::xs);
    col->addWidget(label(QStringLiteral("Providers"), "heading"));
    col->addWidget(label(QStringLiteral("Enabled providers, in the order omp prefers them."), "caption", "muted"));
    const auto move = [this](std::size_t from, std::size_t to) {
        std::swap(edit_.providers[from], edit_.providers[to]);
        render();
    };
    const auto n = edit_.providers.size();
    for (std::size_t i = 0; i < n; ++i) {
        const auto& p = edit_.providers[i];
        auto* box = new QCheckBox(qs(p.name.empty() ? p.id : p.name));
        box->setChecked(p.enabled);
        QObject::connect(box, &QCheckBox::toggled, this, [this, i](bool on) { edit_.providers[i].enabled = on; });
        col->addWidget(hrow({box, icon_button(Icon::ChevronUp, QStringLiteral("Earlier"), i > 0 ? Callback{[move, i] { move(i, i - 1); }} : Callback{}),
                             icon_button(Icon::ChevronDown, QStringLiteral("Later"), i + 1 < n ? Callback{[move, i] { move(i, i + 1); }} : Callback{})}));
    }
    return card(w);
}

QWidget* SettingsPage::overrides_card() {
    auto* w = new QWidget;
    auto* col = flush(w, Size::s);
    col->addWidget(label(QStringLiteral("Model overrides"), "heading"));
    const auto names = om::names(om::OverrideKey{});
    for (std::size_t i = 0; i < edit_.overrides.size(); ++i) {
        col->addWidget(hrow({label(qs(edit_.overrides[i].selector), "body"), icon_button(Icon::X, QStringLiteral("Remove override"), [this, i] {
                                 edit_.overrides.erase(edit_.overrides.begin() + static_cast<std::ptrdiff_t>(i));
                                 overrides_.erase(overrides_.begin() + static_cast<std::ptrdiff_t>(i));
                                 render();
                             })}));
        for (std::size_t f = 0; f < om::OVERRIDE_FIELDS.size(); ++f) {
            const auto key = om::OVERRIDE_FIELDS[f];
            const auto hint = key == om::OverrideKey::Reasoning || key == om::OverrideKey::PreferWebsockets ? QStringLiteral("true or false") : QString();
            auto* field = line(overrides_[i][f], hint, [this, i, f](const QString& t) { overrides_[i][f] = t; });
            col->addWidget(hrow({label(qs(names[static_cast<std::size_t>(key)]), "label"), field}));
        }
    }
    auto* add = line({}, QStringLiteral("provider/model"), [](const QString&) {});
    add->setCompleter(completer());
    auto add_override = [this, add] {
        const auto selector = ss(add->text());
        if (!om::ModelRef::parse(selector)) return notify(QStringLiteral("Write the model as provider/model"));
        if (std::ranges::any_of(edit_.overrides, [&](const auto& o) { return o.selector == selector; })) return notify(QStringLiteral("That model has overrides"));
        edit_.overrides.push_back({selector, {}});
        overrides_.emplace_back();
        render();
    };
    QObject::connect(add, &QLineEdit::returnPressed, add, add_override);
    col->addWidget(hrow({add, button(QStringLiteral("Override"), "secondary", add_override)}));
    return card(w);
}

QWidget* SettingsPage::custom_card() {
    auto* w = new QWidget;
    auto* col = flush(w, Size::s);
    col->addWidget(label(QStringLiteral("Custom providers"), "heading"));
    col->addWidget(label(QStringLiteral("The key is read from an environment variable; name the variable, never the key."), "caption", "muted"));
    const auto names = om::names(om::AuthMode{});
    for (std::size_t i = 0; i < edit_.custom_providers.size(); ++i) {
        auto& p = edit_.custom_providers[i];
        auto field = [&](const QString& name, const std::string& value, const QString& hint, std::string om::CustomProvider::*member) {
            col->addWidget(hrow({label(name, "label"), line(qs(value), hint, [this, i, member](const QString& t) { edit_.custom_providers[i].*member = ss(t); })}));
        };
        col->addWidget(hrow({label(qs(p.id.empty() ? std::string("New provider") : p.id), "body"), icon_button(Icon::X, QStringLiteral("Remove provider"), [this, i] {
                                 edit_.custom_providers.erase(edit_.custom_providers.begin() + static_cast<std::ptrdiff_t>(i));
                                 render();
                             })}));
        field(QStringLiteral("Id"), p.id, QStringLiteral("my-provider"), &om::CustomProvider::id);
        field(QStringLiteral("Base URL"), p.base_url, QStringLiteral("https://\u2026"), &om::CustomProvider::base_url);
        auto* api = new QComboBox;
        for (auto a : om::APIS) api->addItem(qs(a));
        api->setCurrentText(qs(p.api));
        QObject::connect(api, &QComboBox::currentTextChanged, this, [this, i](const QString& t) { edit_.custom_providers[i].api = ss(t); });
        col->addWidget(hrow({label(QStringLiteral("API"), "label"), api}));
        auto* auth = new QComboBox;
        for (auto a : names) auth->addItem(qs(a));
        auth->setCurrentIndex(static_cast<int>(p.auth));
        QObject::connect(auth, &QComboBox::currentIndexChanged, this, [this, i](int a) { edit_.custom_providers[i].auth = static_cast<om::AuthMode>(a); });
        col->addWidget(hrow({label(QStringLiteral("Auth"), "label"), auth}));
        field(QStringLiteral("Key variable"), p.api_key_env, QStringLiteral("MY_PROVIDER_API_KEY"), &om::CustomProvider::api_key_env);
        QStringList models;
        for (const auto& m : p.models) models << qs(m);
        col->addWidget(hrow({label(QStringLiteral("Models"), "label"), line(models.join(QStringLiteral(", ")), QStringLiteral("model-a, model-b"), [this, i](const QString& t) {
                                 auto& out = edit_.custom_providers[i].models;
                                 out.clear();
                                 for (const auto& m : t.split(u',', Qt::SkipEmptyParts))
                                     if (!m.trimmed().isEmpty()) out.push_back(ss(m));
                             })}));
    }
    col->addWidget(hrow({new QWidget, button(QStringLiteral("Add provider"), "secondary", [this] {
                             edit_.custom_providers.push_back({});
                             render();
                         })}));
    return card(w);
}

QWidget* SettingsPage::harnesses_card() {
    if (edit_.harnesses.empty()) return nullptr;
    auto* w = new QWidget;
    auto* col = flush(w, Size::s);
    col->addWidget(label(QStringLiteral("Other harnesses"), "heading"));
    for (std::size_t i = 0; i < edit_.harnesses.size(); ++i) {
        const auto& h = edit_.harnesses[i];
        col->addWidget(label(QStringLiteral("%1 \u00b7 %2").arg(qs(h.name), qs(h.config_path)), "caption", "muted"));
        auto* model = line(qs(h.model), QStringLiteral("Its default model"), [this, i](const QString& t) { edit_.harnesses[i].model = ss(t); });
        auto* effort = new QComboBox;
        effort->addItem(QStringLiteral("default"), QString());
        for (const auto& e : h.efforts) effort->addItem(qs(e), qs(e));
        if (!h.effort.empty() && effort->findData(qs(h.effort)) < 0) effort->addItem(qs(h.effort), qs(h.effort));
        effort->setCurrentIndex(std::max(0, effort->findData(qs(h.effort))));
        QObject::connect(effort, &QComboBox::currentIndexChanged, this, [this, i, effort](int) { edit_.harnesses[i].effort = ss(effort->currentData().toString()); });
        col->addWidget(hrow({label(qs(h.name), "label"), model, effort}));
    }
    return card(w);
}

std::expected<om::ModelSettings, QStringList> SettingsPage::draft() const {
    auto out = edit_;
    QStringList problems;
    const auto names = om::names(om::OverrideKey{});
    for (std::size_t i = 0; i < out.overrides.size(); ++i) {
        out.overrides[i].fields.clear();
        for (std::size_t f = 0; f < om::OVERRIDE_FIELDS.size(); ++f) {
            const auto key = om::OVERRIDE_FIELDS[f];
            const auto name = names[static_cast<std::size_t>(key)];
            auto v = parse_override(key, overrides_[i][f]);
            if (!v) problems << QStringLiteral("%1 %2: %3").arg(qs(out.overrides[i].selector), qs(name), v.error());
            else if (*v) out.overrides[i].fields.push_back({std::string(name), **v});
        }
    }
    std::vector<std::string> ids;
    for (const auto& p : out.custom_providers) {
        const auto id = qs(p.id.empty() ? std::string("(no id)") : p.id);
        if (!om::is_provider_id(p.id)) problems << QStringLiteral("%1: the id takes letters, digits, '-', '_' and '.'").arg(id);
        if (std::ranges::find(ids, p.id) != ids.end()) problems << QStringLiteral("%1: two providers have this id").arg(id);
        ids.push_back(p.id);
        if (p.base_url.empty()) problems << QStringLiteral("%1: needs a base URL").arg(id);
        // A key pasted where its variable goes is refused, so it never reaches a file.
        if (!p.api_key_env.empty() && !om::is_env_var_name(p.api_key_env))
            problems << QStringLiteral("%1: name the key's environment variable (upper case, digits, _), not the key").arg(id);
    }
    for (const auto& r : out.roles)
        if (auto valid = om::validate_role_name(r.role); !valid) problems << qs(valid.error().msg);
    if (!problems.isEmpty()) return std::unexpected(problems);
    return out;
}

void SettingsPage::save() {
    auto settings = draft();
    if (!settings) {
        errors_->setText(settings.error().join(u'\n'));
        return;
    }
    errors_->setText(QStringLiteral("Saving\u2026"));
    async(this, [b = backend_, s = std::move(*settings)] { return b->save_settings(s); }, [this](std::expected<om::ModelSettings, std::vector<om::ValidationError>> result) {
        if (!result) {
            QStringList lines;
            for (const auto& e : result.error()) lines << QStringLiteral("%1: %2").arg(qs(e.location), qs(e.message));
            errors_->setText(lines.join(u'\n'));
            return;
        }
        base_ = std::move(*result);
        revert();
        notify_ok(QStringLiteral("Model settings saved"));
    });
}

// The composer's model and effort pickers for the shown session: the models its running harness
// lists (the current one too when unlisted), the levels the current model takes, and rows that open
// the model settings. A pick goes to the running harness, else waits for the session to resume.
class ComposerModels : public QObject {
  public:
    ComposerModels(Workbench& wb, QTabWidget* tabs);

  private:
    struct Chosen {
        std::optional<std::string> model, effort;
    };
    [[nodiscard]] Chosen current() const;
    void sync();
    void list();
    void pick_model(const QString& id);
    void pick_effort(const QString& id);
    void show(int tab);

    Workbench& wb_;
    QTabWidget* tabs_;
    // Models each harness listed, by harness id.
    std::map<std::string, std::vector<contracts::HarnessModel>> listed_;
    std::set<std::string> listing_;
    // Picks the session's DOM may not show yet, by session id.
    std::map<std::string, Chosen> chosen_;
};

ComposerModels::ComposerModels(Workbench& wb, QTabWidget* tabs) : QObject(tabs), wb_(wb), tabs_(tabs) {
    using K = SessionEvent::Kind;
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent& e) {
        const auto* s = wb_.runtime.active();
        if (e.kind == K::Activated || ((e.kind == K::Started || e.kind == K::Loaded || e.kind == K::Patch) && s && e.id == s->id)) sync();
    });
    // A pick made while the session wasn't running goes into its resume.
    wb.runtime.contribute.push_back([this](contracts::SessionConfig& config, const Target& target) {
        const auto it = target.resume ? chosen_.find(config.session_id) : chosen_.end();
        if (it == chosen_.end()) return;
        if (it->second.model) config.model = it->second.model, config.model_role.reset();
        if (it->second.effort) config.effort = it->second.effort;
    });
    const auto add = [&](const char* id, const char* title, std::function<bool()> when, std::function<void()> run) {
        wb.commands.add({.id = QLatin1String(id), .title = QString::fromUtf8(title), .section = QStringLiteral("Models"), .when = std::move(when),
                         .run = [run = std::move(run)](const QString&) { run(); }});
    };
    add("models.switch", "Switch model", [this] { return wb_.runtime.active() != nullptr; }, [this] {
        if (!wb_.composer || !wb_.composer->open_picker(QStringLiteral("Model"))) show(1);
    });
    add("models.settings", "Model settings", {}, [this] { show(2); });
    add("models.sign-in", "Sign in", {}, [this] { show(0); });
}

void ComposerModels::show(int tab) {
    if (wb_.settings) wb_.settings->open(QStringLiteral("models"));
    tabs_->setCurrentIndex(tab);
}

ComposerModels::Chosen ComposerModels::current() const {
    const auto* s = wb_.runtime.active();
    if (!s) return {};
    Chosen out;
    if (auto it = chosen_.find(s->id.str()); it != chosen_.end()) out = it->second;
    if (const auto* root = s->dom.root()) {
        const auto read = [root](std::string_view name) { return root->str_attr(name).transform([](auto v) { return std::string(v); }); };
        if (!out.model) out.model = read(core::attr::MODEL);
        if (!out.effort) out.effort = read(core::attr::EFFORT);
    }
    return out;
}

void ComposerModels::list() {
    const auto* s = wb_.runtime.active();
    if (!s || !s->harness || !s->harness->caps().list_models) return;
    std::string harness(s->harness->harness());
    if (listed_.contains(harness) || !listing_.insert(harness).second) return;
    async(this, [engine = s->harness] { return engine->models(); }, [this, harness](Result<std::vector<contracts::HarnessModel>> models) {
        listing_.erase(harness);
        if (!models) return report(u"Can't list the models", models.error());
        listed_[harness] = std::move(*models);
        sync();
    });
}

void ComposerModels::sync() {
    if (!wb_.composer) return;
    list();
    const auto* s = wb_.runtime.active();
    const auto now = current();
    const auto harness = s ? s->harness_id() : std::nullopt;
    const auto it = harness ? listed_.find(std::string(*harness)) : listed_.end();
    static const std::vector<contracts::HarnessModel> none;
    const auto& models = it == listed_.end() ? none : it->second;
    PickerSpec model{QStringLiteral("Model"), {}, qs(now.model.value_or("")), {}, [this](const QString& id) { pick_model(id); }};
    std::vector<std::string> efforts;
    for (const auto& m : models) {
        model.choices.push_back({qs(m.id), qs(m.name.empty() ? m.id : m.name), qs(m.provider)});
        if (now.model == m.id) efforts = m.efforts;
    }
    if (now.model && std::ranges::none_of(models, [&](const auto& m) { return m.id == *now.model; }))
        model.choices.push_back({qs(*now.model), qs(*now.model), {}});
    if (s) model.actions = {{QStringLiteral(":settings"), QStringLiteral("Model settings\u2026")}, {QStringLiteral(":sign-in"), QStringLiteral("Sign in\u2026")}};
    if (now.effort && std::ranges::find(efforts, *now.effort) == efforts.end()) efforts.push_back(*now.effort);
    PickerSpec effort{QStringLiteral("Effort"), {}, qs(now.effort.value_or("")), {}, [this](const QString& id) { pick_effort(id); }};
    for (const auto& e : efforts) effort.choices.push_back({qs(e), qs(e), {}});
    wb_.composer->set_picker(QStringLiteral("model"), std::move(model));
    wb_.composer->set_picker(QStringLiteral("effort"), std::move(effort));
}

void ComposerModels::pick_model(const QString& id) {
    if (id == QStringLiteral(":settings")) return show(2);
    if (id == QStringLiteral(":sign-in")) return show(0);
    const auto* s = wb_.runtime.active();
    if (!s) return;
    auto key = s->id.str();
    auto model = ss(id);
    if (!s->harness) {
        notify(QStringLiteral("This session continues on %1 when it resumes").arg(id));
        chosen_[key].model = std::move(model);
        return sync();
    }
    if (!s->harness->caps().set_model) return notify(QStringLiteral("This harness can't switch models in a running session"));
    wb_.runtime.command(s->id, "Can't switch the model", contracts::SetModel{model, std::nullopt}, [this, key, model](bool ok) {
        if (!ok) return;
        chosen_[key].model = model;
        sync();
    });
}

void ComposerModels::pick_effort(const QString& id) {
    const auto* s = wb_.runtime.active();
    if (!s) return;
    auto key = s->id.str();
    auto effort = ss(id);
    if (!s->harness) {
        notify(QStringLiteral("This session continues with %1 effort when it resumes").arg(id));
        chosen_[key].effort = std::move(effort);
        return sync();
    }
    if (!s->harness->caps().set_effort) return notify(QStringLiteral("This harness can't change effort in a running session"));
    wb_.runtime.command(s->id, "Can't set the effort", contracts::SetEffort{effort}, [this, key, effort](bool ok) {
        if (!ok) return;
        chosen_[key].effort = effort;
        sync();
    });
}

} // namespace

QWidget* models_section(Workbench& wb) {
    auto backend = wb.services.models;
    auto* tabs = new QTabWidget;
    tabs->setDocumentMode(true);
    new ComposerModels(wb, tabs);
    if (!backend) {
        tabs->addTab(empty_state(Icon::Cpu, QStringLiteral("No model backend"), QStringLiteral("omp isn't available")), QStringLiteral("Models"));
        return tabs;
    }
    auto* signin = new SignInPage(backend);
    auto* roles = new RolesPage(backend);
    auto* settings = new SettingsPage(backend);
    tabs->addTab(signin, QStringLiteral("Sign in"));
    tabs->addTab(roles, QStringLiteral("Roles"));
    tabs->addTab(settings, QStringLiteral("Settings"));
    // Each page reads when first shown; unsaved settings edits stay.
    QObject::connect(tabs, &QTabWidget::currentChanged, tabs, [signin, roles, settings](int page) {
        if (page == 0) signin->reload();
        else if (page == 1) roles->reload();
        else settings->reload();
    });
    signin->reload();
    return tabs;
}

} // namespace loa::ui
