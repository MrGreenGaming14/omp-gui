// `omp usage --json` and the Usage screen.

#include "core/usage.hpp"

#include <algorithm>

#include <QDateTime>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <QVBoxLayout>

#include "core/main_window.hpp"
#include "core/workbench.hpp"
#include "kit/text.hpp"
#include "kit/widgets.hpp"

namespace loa::ui {

namespace usage {

namespace {

QString provider_name(const QString& id) {
    if (id == u"anthropic") return QStringLiteral("Anthropic");
    if (id == u"openai-codex") return QStringLiteral("OpenAI Codex");
    if (id == u"openai") return QStringLiteral("OpenAI");
    if (id == u"google" || id == u"gemini") return QStringLiteral("Google");
    return id.isEmpty() ? id : id.left(1).toUpper() + id.mid(1);
}

std::optional<std::int64_t> integer(const QJsonValue& v) {
    return v.isDouble() ? std::optional<std::int64_t>(v.toInteger()) : std::nullopt;
}

Account account(const QString& provider, const QJsonObject& report) {
    const auto metadata = report[u"metadata"].toObject();
    Account out{QStringLiteral("Account"), {}, {}, 0, 0};
    for (auto key : {u"orgName", u"email", u"accountId"})
        if (auto value = metadata[key].toString(); !value.isEmpty()) {
            out.label = value;
            break;
        }
    if (metadata[u"credentialId"].isString()) out.reset_target = provider + u'/' + metadata[u"credentialId"].toString();
    for (const auto& item : report[u"limits"].toArray()) {
        const auto limit = item.toObject();
        const auto window = limit[u"window"].toObject();
        // A value, not `auto`: `operator[]` on the temporary object returns a reference into it.
        const QJsonValue used = limit[u"amount"].toObject()[u"usedFraction"];
        out.limits.push_back({limit[u"label"].toString(QStringLiteral("Limit")), window[u"id"].toString(),
                              used.isDouble() ? std::optional<float>(float(used.toDouble())) : std::nullopt,
                              integer(window[u"resetsAt"])});
    }
    const auto credits = report[u"resetCredits"].toObject();
    out.resets = std::uint64_t(std::max<qint64>(0, credits[u"availableCount"].toInteger()));
    out.usable = std::uint64_t(std::max<qint64>(0, credits[u"redeemableCount"].toInteger()));
    return out;
}

QString capacity(const QJsonArray& windows) {
    QStringList parts;
    for (const auto& item : windows) {
        const auto w = item.toObject();
        const auto meter = w[u"meter"].isString() ? u' ' + w[u"meter"].toString() : QString();
        parts << QStringLiteral("%1%2 %3 of %4 used")
                     .arg(w[u"window"].toString(), meter, QString::number(w[u"usedAccounts"].toDouble(), 'f', 2))
                     .arg(w[u"accounts"].toInteger());
    }
    return parts.join(QStringLiteral(" · "));
}

} // namespace

std::optional<float> Provider::peak() const {
    std::optional<float> peak;
    for (const auto& a : accounts)
        for (const auto& l : a.limits)
            if (l.fraction) peak = std::max(peak.value_or(*l.fraction), *l.fraction);
    return peak;
}

std::optional<std::pair<float, QString>> Report::meter() const {
    std::optional<std::pair<float, QString>> best;
    for (const auto& p : providers)
        for (const auto& a : p.accounts)
            for (const auto& l : a.limits)
                // Keeps the last of equal maxima.
                if (l.fraction && (!best || *l.fraction >= best->first)) best = std::pair{*l.fraction, l.window};
    return best;
}

std::expected<Report, QString> parse(const QByteArray& json) {
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError) return std::unexpected(QStringLiteral("omp usage printed invalid JSON: ") + error.errorString());
    const auto root = doc.object();
    Report out{integer(root[u"generatedAt"]).value_or(0), {}};
    for (const auto& item : root[u"reports"].toArray()) {
        const auto report = item.toObject();
        const auto id = report[u"provider"].toString(QStringLiteral("unknown"));
        auto it = std::ranges::find(out.providers, id, &Provider::id);
        if (it == out.providers.end()) it = out.providers.insert(out.providers.end(), Provider{id, provider_name(id), {}, {}});
        it->accounts.push_back(account(id, report));
    }
    const auto capacities = root[u"capacity"].toObject();
    for (auto& p : out.providers) p.capacity = capacity(capacities[p.id].toArray());
    return out;
}

} // namespace usage

namespace {

constexpr int REFRESH_MS = 300'000;

const char* used_tone(float fraction) { return fraction >= 0.5F ? "warn" : "muted"; }

QString percent(float fraction) { return QString::number(double(fraction) * 100.0, 'f', 0) + u'%'; }

QVBoxLayout* flush(QWidget* w, Size spacing) {
    auto* box = column(w, Size::xs, spacing);
    box->setContentsMargins(0, 0, 0, 0);
    return box;
}

QHBoxLayout* line(QWidget* w) {
    auto* row = new QHBoxLayout(w);
    row->setContentsMargins(0, 0, 0, 0);
    return row;
}

} // namespace

Usage::Usage(Workbench& wb) : QWidget(wb.window), wb_(wb) {
    setAccessibleName(QStringLiteral("Usage"));
    hide();
    auto* box = column(this);
    updated_ = label({}, "caption", "faint");
    box->addWidget(section_header(QStringLiteral("Usage"),
                                  {updated_, button(QStringLiteral("Refresh"), "ghost", [this] { refresh(); }),
                                   icon_button(Icon::X, QStringLiteral("Close"), [this] { wb_.window->close_screen(); })}));
    auto* body = new QWidget;
    rows_ = column(body, Size::xs, Size::m);
    box->addWidget(scroller(body), 1);
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &Usage::refresh);
    timer->start(REFRESH_MS);
    refresh();
}

// A running `omp usage` is killed with the widget; its finished signal must not reach the sidebar,
// which the window may already have destroyed.
Usage::~Usage() {
    for (auto* p : findChildren<QProcess*>(Qt::FindDirectChildrenOnly)) p->disconnect();
}

void Usage::omp(const QStringList& args, std::function<void(std::expected<QByteArray, QString>)> done) {
    auto* process = new QProcess(this);
    const auto what = args.mid(0, 2).join(u' ');
    connect(process, &QProcess::errorOccurred, process, [process, what, done](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart) return;
        done(std::unexpected(QStringLiteral("Couldn't run omp %1: %2").arg(what, process->errorString())));
        process->deleteLater();
    });
    connect(process, &QProcess::finished, process, [process, what, done](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        if (status != QProcess::NormalExit || code != 0)
            return done(std::unexpected(QStringLiteral("omp %1 failed: %2").arg(what, QString::fromUtf8(process->readAllStandardError()).trimmed())));
        done(process->readAllStandardOutput());
    });
    process->start(QStringLiteral("omp"), args);
}

void Usage::refresh() {
    if (loading_) return;
    loading_ = true;
    rebuild();
    omp({QStringLiteral("usage"), QStringLiteral("--json")}, [this](std::expected<QByteArray, QString> json) {
        loading_ = false;
        report_ = json ? usage::parse(*json) : std::unexpected(json.error());
        wb_.window->sidebar().set_usage(*report_ ? (*report_)->meter() : std::nullopt);
        rebuild();
    });
}

void Usage::spend(const QString& target) {
    spending_ = target;
    rebuild();
    omp({QStringLiteral("usage"), QStringLiteral("reset"), target}, [this](std::expected<QByteArray, QString> result) {
        spending_.clear();
        if (!result) report_ = std::unexpected(result.error());
        refresh();
    });
}

void Usage::rebuild() {
    if (loading_) updated_->setText(QStringLiteral("Updating…"));
    else if (report_ && *report_) updated_->setText(QStringLiteral("Updated ") + format_age((*report_)->generated_at));
    else updated_->clear();
    clear(rows_);
    auto note = [this](const QString& text) { rows_->addWidget(label(text, "body", "muted")); };
    if (!report_) note(QStringLiteral("Reading usage from omp…"));
    else if (!*report_) note(report_->error());
    else if ((*report_)->providers.empty()) note(QStringLiteral("No signed-in providers report usage."));
    else
        for (const auto& p : (*report_)->providers) rows_->addWidget(provider_view(p));
    rows_->addWidget(rule());
    rows_->addWidget(label(QStringLiteral("Same numbers as omp’s /usage. Resets apply to an account, not a session."), "caption", "faint"));
    rows_->addStretch(1);
}

QWidget* Usage::provider_view(const usage::Provider& provider) {
    const float peak = provider.peak().value_or(0.0F);
    const auto n = provider.accounts.size();
    const bool open = open_.contains(provider.id);
    auto* out = new QWidget;
    auto* parts = flush(out, Size::xs);
    auto* summary = new QWidget;
    auto* row = line(summary);
    auto* bar = new Meter;
    bar->set(peak);
    bar->setFixedWidth(theme().size(Size::label_column) / 2);
    row->addWidget(bar);
    row->addWidget(label(QStringLiteral("Highest %1 used").arg(percent(peak)), "label", used_tone(peak)));
    row->addStretch(1);
    parts->addWidget(summary);
    const auto title = QStringLiteral("%1 · %2").arg(provider.name, n == 1 ? QStringLiteral("1 account") : QStringLiteral("%1 accounts").arg(n));
    auto* toggle = button(title, "row", [this, id = provider.id] {
        if (!open_.erase(id)) open_.insert(id);
        rebuild();
    });
    toggle->setIcon(qicon(open ? Icon::ChevronDown : Icon::ChevronRight));
    parts->addWidget(toggle);
    if (!open) return out;
    for (const auto& a : provider.accounts) parts->addWidget(account_view(a));
    if (!provider.capacity.isEmpty()) parts->addWidget(label(provider.capacity, "caption", "faint"));
    return out;
}

QWidget* Usage::account_view(const usage::Account& account) {
    const auto [left, usable] = std::pair{account.resets, account.usable};
    QString resets;
    if (left == 0) resets = QStringLiteral("No saved resets");
    else if (left == 1 && usable == 0) resets = QStringLiteral("1 saved reset");
    else if (usable == 0) resets = QStringLiteral("%1 saved resets").arg(left);
    else resets = QStringLiteral("%1 saved resets, %2 usable now").arg(left).arg(usable);
    auto* content = new QWidget;
    auto* rows = flush(content, Size::m);
    auto* head = new QWidget;
    auto* row = line(head);
    row->addWidget(label(account.label), 1);
    row->addWidget(label(resets, "caption", "muted"));
    if (!account.reset_target.isEmpty() && usable > 0) {
        const bool busy = spending_ == account.reset_target;
        Callback on;
        if (!busy && spending_.isEmpty()) on = [this, target = account.reset_target] { spend(target); };
        row->addWidget(button(busy ? QStringLiteral("Using…") : QStringLiteral("Use a reset"), "secondary", std::move(on)));
    }
    rows->addWidget(head);
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for (const auto& limit : account.limits) {
        auto* block = new QWidget;
        auto* parts = flush(block, Size::xs);
        auto* title = new QWidget;
        auto* title_row = line(title);
        title_row->addWidget(label(limit.label, "label"), 1);
        title_row->addWidget(limit.fraction ? label(percent(*limit.fraction) + QStringLiteral(" used"), "label", used_tone(*limit.fraction))
                                            : label(QStringLiteral("Not reported"), "label", "faint"));
        parts->addWidget(title);
        auto* bar = new Meter;
        bar->set(limit.fraction.value_or(0.0F));
        parts->addWidget(bar);
        if (limit.fraction && limit.resets_at)
            parts->addWidget(label(QStringLiteral("Resets in ") + format_duration(std::max<std::int64_t>(0, *limit.resets_at - now)), "caption", "faint"));
        rows->addWidget(block);
    }
    return card(content);
}

Usage& start_usage(Workbench& wb) {
    // `show_screen` reparents the screen into the window's page stack, so search the whole tree.
    if (auto* existing = wb.window->findChild<Usage*>()) return *existing;
    return *new Usage(wb);
}

void open_usage(Workbench& wb) {
    auto& usage = start_usage(wb);
    wb.window->show_screen(QStringLiteral("usage"), &usage);
    usage.refresh();
}

} // namespace loa::ui
