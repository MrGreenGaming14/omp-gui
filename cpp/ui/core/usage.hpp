#pragma once

// Provider limits and saved resets from `omp usage --json`: the sidebar meter (refreshed every five
// minutes) and the Usage screen.

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include <QString>
#include <QWidget>

class QLabel;
class QVBoxLayout;

namespace loa::ui {

struct Workbench;

namespace usage {

// One limit window of an account, e.g. "Claude 7 Day" at 51%.
struct Limit {
    QString label;
    // Short window name for the meter, e.g. "7d".
    QString window;
    // Used share, 0 to 1; none when the provider did not report it.
    std::optional<float> fraction;
    // Unix milliseconds of the next reset.
    std::optional<std::int64_t> resets_at;
};

// One signed-in account of a provider.
struct Account {
    QString label;
    // `<provider>/<credential id>`, what `omp usage reset` takes.
    QString reset_target;
    std::vector<Limit> limits;
    // Saved resets left, and how many of them can be spent now.
    std::uint64_t resets = 0, usable = 0;
};

struct Provider {
    QString id, name;
    std::vector<Account> accounts;
    // omp's capacity line, e.g. "5h 0.11 of 2 used · 7d 0.71 of 2 used".
    QString capacity;
    // The highest used share across this provider's limits.
    [[nodiscard]] std::optional<float> peak() const;
};

struct Report {
    std::int64_t generated_at = 0;
    std::vector<Provider> providers;
    // The sidebar meter: the tightest limit across every provider.
    [[nodiscard]] std::optional<std::pair<float, QString>> meter() const;
};

// Reads `omp usage --json`.
[[nodiscard]] std::expected<Report, QString> parse(const QByteArray& json);

} // namespace usage

// The Usage screen; also feeds `Sidebar::set_usage`. Lives as long as the main window.
// Q_OBJECT: `start_usage` finds it with `findChild<Usage*>`, which without it matches any widget.
class Usage : public QWidget {
    Q_OBJECT
  public:
    explicit Usage(Workbench& wb);
    ~Usage() override;
    void refresh();

  private:
    // Runs `omp args`; `done` gets stdout, or stderr as the error.
    void omp(const QStringList& args, std::function<void(std::expected<QByteArray, QString>)> done);
    void spend(const QString& target);
    void rebuild();
    [[nodiscard]] QWidget* provider_view(const usage::Provider& provider);
    [[nodiscard]] QWidget* account_view(const usage::Account& account);

    Workbench& wb_;
    QLabel* updated_;
    QVBoxLayout* rows_;
    std::optional<std::expected<usage::Report, QString>> report_;
    bool loading_ = false;
    std::set<QString> open_;
    QString spending_;
};

// Creates the Usage feature under the main window once and starts the meter's refresh.
Usage& start_usage(Workbench& wb);
// Shows the Usage screen and refreshes it.
void open_usage(Workbench& wb);

} // namespace loa::ui
