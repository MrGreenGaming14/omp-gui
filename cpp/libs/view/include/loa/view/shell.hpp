#pragma once

// The app frame: sidebar sessions, nodes and usage, the right panel's tabs, and what the frame
// asks the app to do.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "loa/contracts/session.hpp"
#include "loa/runtime/thin.hpp"
#include "loa/view/theme.hpp"

namespace loa::view::shell {

using loa::contracts::SessionSummary;

// The sidebar footer's usage meter: the used share (0 to 1) of the tightest limit and its window, e.g. "7d".
LOA_VIEW_RECORD(UsageMeter, float fraction = 0; std::string label);

// Which machine's sessions the sidebar lists: every node (`node` empty) or one by key.
struct NodeFilter {
    std::optional<std::string> node;

    [[nodiscard]] bool matches(std::string_view key) const noexcept { return !node || *node == key; }

    friend bool operator==(const NodeFilter&, const NodeFilter&) = default;
};

// A machine the sidebar lists sessions of: `key` as written in `<session node>`, `local` for the app's own.
LOA_VIEW_RECORD(NodeStatus, std::string key; std::string name; bool online = false; bool local = false);

// One tab of the right panel; the app draws the body of the active one by `id`.
LOA_VIEW_RECORD(PanelTab, std::string id; std::string title; std::optional<theme::Icon> icon);

// `NewProject` is the `+` in the Projects header, `NewSessionIn` the `+` on a project row;
// `DeleteProject` keeps its sessions; `MoveSession` to `std::nullopt` takes it out of every project.
namespace sidebar_intent {
LOA_VIEW_RECORD(NewSession);
LOA_VIEW_RECORD(OpenSession, std::string id);
LOA_VIEW_RECORD(OpenProject, std::string project);
LOA_VIEW_RECORD(OpenPeers);
LOA_VIEW_RECORD(OpenTools);
LOA_VIEW_RECORD(OpenUpdates);
LOA_VIEW_RECORD(OpenUsage);
LOA_VIEW_RECORD(OpenConfigs);
LOA_VIEW_RECORD(OpenSettings);
LOA_VIEW_RECORD(SetPinned, std::string id; bool pinned = false);
LOA_VIEW_RECORD(SetProjectPinned, std::string project; bool pinned = false);
LOA_VIEW_RECORD(DeleteSession, std::string id);
LOA_VIEW_RECORD(NewProject);
LOA_VIEW_RECORD(NewSessionIn, std::string project);
LOA_VIEW_RECORD(DeleteProject, std::string project);
LOA_VIEW_RECORD(MoveSession, std::string id; std::optional<std::string> project);
} // namespace sidebar_intent

using SidebarIntent = loa::runtime::Thin<sidebar_intent::NewSession, sidebar_intent::OpenSession, sidebar_intent::OpenProject,
                                         sidebar_intent::OpenPeers, sidebar_intent::OpenTools, sidebar_intent::OpenUpdates,
                                         sidebar_intent::OpenUsage, sidebar_intent::OpenConfigs, sidebar_intent::OpenSettings,
                                         sidebar_intent::SetPinned, sidebar_intent::SetProjectPinned,
                                         sidebar_intent::DeleteSession, sidebar_intent::NewProject,
                                         sidebar_intent::NewSessionIn, sidebar_intent::DeleteProject,
                                         sidebar_intent::MoveSession>;

// `Sidebar` is navigation from the sidebar, the top bar crumb or the project tabs;
// `CloseProjectTab` keeps the project's sessions open; `SetTheme` persists the pick;
// `ThemeChanged` reports a new token generation so cached looks rebuild.
namespace intent {
LOA_VIEW_RECORD(Sidebar, SidebarIntent intent);
LOA_VIEW_RECORD(CloseProjectTab, std::string project);
LOA_VIEW_RECORD(DetachTab, std::string tab);
LOA_VIEW_RECORD(ShowDetached, std::string tab);
LOA_VIEW_RECORD(ReattachTab, std::string tab);
LOA_VIEW_RECORD(SetTheme, theme::ThemeRef theme);
LOA_VIEW_RECORD(ThemeChanged, std::uint64_t generation = 0);
} // namespace intent

using Intent = loa::runtime::Thin<intent::Sidebar, intent::CloseProjectTab, intent::DetachTab, intent::ShowDetached,
                                  intent::ReattachTab, intent::SetTheme, intent::ThemeChanged>;

} // namespace loa::view::shell
