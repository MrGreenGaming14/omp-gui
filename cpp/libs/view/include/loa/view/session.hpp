#pragma once

// The session screen: composer rows and intents, decision-card and transcript intents, the
// unattended policy, and the ports the app implements. Transcript and decision cards render the
// session DOM (`loa::core`) directly.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/value.hpp"
#include "loa/runtime/thin.hpp"
#include "loa/settings/app/schema.hpp"
#include "loa/view/version.hpp"

namespace loa::view::session {

using loa::contracts::Answer;
using loa::contracts::Attachment;
using loa::contracts::Prompt;
using loa::core::SessionMode;

} // namespace loa::view::session

namespace loa::view::session::composer {

// An image pasted or dropped into the composer, saved at `path`: shown as `[Image #n]` and a card,
// and sent as an `Attachment` while its token is in the text. `size` is in pixels, when known.
LOA_VIEW_RECORD(PastedImage, std::filesystem::path path; std::optional<std::pair<std::uint32_t, std::uint32_t>> size);

// A `/` command offered in the popup; `name` has no slash.
LOA_VIEW_RECORD(Command, std::string name; std::string description);

// A model the session can switch to; `id` is what `set_model` takes, `role` the role it fills.
struct ModelOption {
    std::string id;
    std::string name;
    std::string provider;
    std::optional<std::string> role;

    // "role · name (provider)", without the role part when there is none.
    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const ModelOption&, const ModelOption&) = default;
};

// A row under the model choices that opens something instead of picking a model.
LOA_VIEW_RECORD(PickerAction, std::string id; std::string label);

// A harness prompts can be routed to; unavailable ones are listed, not picked.
LOA_VIEW_RECORD(HarnessOption, std::string id; std::string label; bool available = false; std::optional<std::string> detail);

// A permission level: what the agent may do without asking.
LOA_VIEW_RECORD(AccessOption, std::string id; std::string label; std::string detail);

// The folder a session works in: `path` shortened for display, `full` on hover.
LOA_VIEW_RECORD(Workspace, std::string path; std::string full; std::optional<std::string> branch);

// A plain-text picker option (effort levels, modes).
LOA_VIEW_RECORD(Label, std::string text);

enum class WorkflowKind : std::uint8_t { Managed, HandWritten, None };

LOA_VIEW_RECORD(WorkflowOption, std::string role; std::string label; WorkflowKind kind = WorkflowKind::None; bool current = false);

// `FilesRequested`: the `@` popup opened, pass the project's files back. `PasteImage`: Ctrl+V was
// pressed; save a clipboard image and hand it back with `attach_image`. `ProjectPicked`
// `std::nullopt` is "No project".
namespace intent {
LOA_VIEW_RECORD(Submit, Prompt prompt);
LOA_VIEW_RECORD(Stop);
LOA_VIEW_RECORD(QueueChanged, std::vector<std::string> queue);
LOA_VIEW_RECORD(FilesRequested, std::string query);
LOA_VIEW_RECORD(ModelChanged, ModelOption model);
LOA_VIEW_RECORD(EffortChanged, std::string effort);
LOA_VIEW_RECORD(ModeChanged, SessionMode mode = SessionMode::Normal);
LOA_VIEW_RECORD(AccessChanged, std::string access);
LOA_VIEW_RECORD(HarnessChanged, std::string harness);
LOA_VIEW_RECORD(ModelAction, std::string id);
LOA_VIEW_RECORD(OpenWorkspace);
LOA_VIEW_RECORD(FolderPicked, std::string folder);
LOA_VIEW_RECORD(BrowseFolders);
LOA_VIEW_RECORD(PasteImage);
LOA_VIEW_RECORD(ProjectPicked, std::optional<std::string> project);
LOA_VIEW_RECORD(WorkflowPicked, std::string role);
LOA_VIEW_RECORD(OpenRules);
} // namespace intent

using Intent = loa::runtime::Thin<intent::Submit, intent::Stop, intent::QueueChanged, intent::FilesRequested,
                                  intent::ModelChanged, intent::EffortChanged, intent::ModeChanged, intent::AccessChanged,
                                  intent::HarnessChanged, intent::ModelAction, intent::OpenWorkspace, intent::FolderPicked,
                                  intent::BrowseFolders, intent::PasteImage, intent::ProjectPicked, intent::WorkflowPicked,
                                  intent::OpenRules>;

} // namespace loa::view::session::composer

// Decision cards of one session and the desk over every session, and the unattended policy
// (the central config's `unattended` table) they apply and edit.
namespace loa::view::session::decisions {

using DecisionDefaultView = loa::settings::app::DecisionDefault;
using UnattendedView = loa::settings::app::UnattendedSettings;

// The policy's default for decisions of `kind`; a kind without one waits forever.
[[nodiscard]] inline std::optional<DecisionDefaultView>& for_kind(UnattendedView& policy, loa::core::DecisionKind kind) noexcept {
    using K = loa::core::DecisionKind;
    return kind == K::Approval ? policy.approval : kind == K::Question ? policy.question : kind == K::Plan ? policy.plan : policy.form;
}
[[nodiscard]] inline const std::optional<DecisionDefaultView>& for_kind(const UnattendedView& policy, loa::core::DecisionKind kind) noexcept {
    return for_kind(const_cast<UnattendedView&>(policy), kind);
}

// `Answer` passes to the harness; the card stays locked until the DOM records the answer or the
// app reports it failed.
namespace intent {
LOA_VIEW_RECORD(Answer, loa::core::NodeId decision; loa::contracts::Answer answer);
LOA_VIEW_RECORD(OpenLink, std::string url);
} // namespace intent

using Intent = std::variant<intent::Answer, intent::OpenLink>;

// `PolicyChanged`: the unattended settings changed, persist them.
namespace desk_intent {
LOA_VIEW_RECORD(Answer, std::string session; loa::core::NodeId decision; loa::contracts::Answer answer);
LOA_VIEW_RECORD(OpenLink, std::string url);
LOA_VIEW_RECORD(PolicyChanged, UnattendedView policy);
LOA_VIEW_RECORD(NotifyFailed, std::string message);
} // namespace desk_intent

using DeskIntent =
    std::variant<desk_intent::Answer, desk_intent::OpenLink, desk_intent::PolicyChanged, desk_intent::NotifyFailed>;

} // namespace loa::view::session::decisions

// `Rewind`: a user message was clicked, rewind the session to it.
namespace loa::view::session::transcript {

namespace intent {
LOA_VIEW_RECORD(Rewind, loa::core::NodeId message);
LOA_VIEW_RECORD(OpenLink, std::string url);
} // namespace intent

using Intent = std::variant<intent::Rewind, intent::OpenLink>;

} // namespace loa::view::session::transcript

namespace loa::view::session::port {

// A system notification about a session that needs input: `heading` is its title (e.g. "A session
// needs approval"), `summary` one line about what is asked (tool and command, question, title).
LOA_VIEW_RECORD(Notice, std::string session; std::optional<std::string> session_title; loa::core::NodeId decision;
                loa::core::DecisionKind kind = loa::core::DecisionKind::Approval; std::string heading; std::string summary);

struct NotifyError {
    std::string reason;

    [[nodiscard]] std::string message() const { return "system notification failed: " + reason; }

    friend bool operator==(const NotifyError&, const NotifyError&) = default;
};

using NotifyFuture = loa::contracts::Awaitable<std::expected<void, NotifyError>>;

// Raises notifications off the UI thread.
class Notifier {
  public:
    virtual ~Notifier() = default;
    [[nodiscard]] virtual NotifyFuture notify(const Notice& notice) const = 0;
};

} // namespace loa::view::session::port
