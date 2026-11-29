#pragma once

// Sandbox: `sandbox_task`. Sessions on harnesses that take host tools get the tool from the
// sandbox service, with the providers this machine can run. The Sandbox tab lists the runs (each
// run's patch as a diff to apply) and the providers' settings, status and the stub found.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include <QWidget>

#include "core/workbench.hpp"
#include "loa/sandbox/sandbox.hpp"

class QCheckBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QStackedWidget;
class QVBoxLayout;

namespace loa::ui {

class DiffPane;
class ListEditor;
struct Target;

class SandboxTab final : public QWidget {
    Q_OBJECT
  public:
    explicit SandboxTab(Workbench& wb);
    // Opens the tab on the runs (false) or the settings (true).
    void open(bool settings = false);

  private:
    void contribute(contracts::SessionConfig& config, const Target& target) const;
    void changed(const loa::sandbox::RunEntry& entry);
    void probe();
    void apply(std::uint64_t run);
    void save();
    [[nodiscard]] loa::sandbox::Config draft() const;
    void fill_settings();
    void serve_peers();
    void show_page(bool settings);

    struct PeerNode;
    std::shared_ptr<PeerNode> node_;

    QWidget* build_runs();
    QWidget* build_settings();
    void rebuild_runs();
    void rebuild_detail();
    void rebuild_status();

    Workbench& wb_;
    std::filesystem::path file_;
    std::shared_ptr<loa::sandbox::Service> service_;
    std::optional<std::vector<loa::sandbox::ProviderStatus>> statuses_;
    std::optional<std::uint64_t> selected_, applying_;
    bool probing_ = false;

    QStackedWidget* tabs_ = nullptr;
    QPushButton* pills_[2] = {};
    QListWidget* runs_ = nullptr;
    QLabel* empty_ = nullptr;
    QWidget* detail_ = nullptr;
    QVBoxLayout* detail_layout_ = nullptr;
    DiffPane* diff_ = nullptr;
    QVBoxLayout* status_ = nullptr;
    QLabel* stub_ = nullptr;
    QLineEdit *image_ = nullptr, *fc_kernel_ = nullptr, *fc_rootfs_ = nullptr, *vm_disk_ = nullptr, *vm_kernel_ = nullptr;
    QCheckBox* network_ = nullptr;
    ListEditor* hosts_ = nullptr;
    QPushButton *recheck_ = nullptr, *save_ = nullptr;
};

} // namespace loa::ui
