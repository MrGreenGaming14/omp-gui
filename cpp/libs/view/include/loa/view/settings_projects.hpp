#pragma once

// The project screen: shared instructions, pinned files, the digest model, the ideas notes and
// the project's sessions with their digests and context toggle.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "loa/settings/projects.hpp"
#include "loa/view/version.hpp"

namespace loa::view::settings::projects {

using ::loa::settings::DigestState;
using ::loa::settings::PinnedFile;

// `digest_model` `std::nullopt` uses the summarizer's default. `folder`, where the project's new
// chats start, isn't edited with the rest and is kept as stored. `ideas_in_context` puts the
// ideas notes into the context of new chats.
LOA_VIEW_RECORD(ProjectSettings, std::string instructions; std::vector<PinnedFile> pinned;
                std::optional<std::string> digest_model; std::optional<std::string> folder; bool ideas_in_context = false);

LOA_VIEW_RECORD(Digest, std::string summary; std::vector<std::string> decisions);

// `last_active` is in Unix milliseconds.
LOA_VIEW_RECORD(SessionRow, std::string id; std::optional<std::string> title; std::optional<std::string> harness;
                std::int64_t last_active = 0; std::size_t turns = 0; bool excluded = false;
                DigestState digest_state = DigestState::Missing; std::optional<Digest> digest;
                std::optional<std::string> digest_model);

// Sessions newest activity first; `ideas` is the ideas notes (empty when none) or why they can't be read.
LOA_VIEW_RECORD(ProjectOverview, std::optional<std::string> cwd; ProjectSettings settings;
                std::expected<std::string, std::string> ideas; std::vector<SessionRow> sessions);

// `modified` is in Unix milliseconds.
LOA_VIEW_RECORD(OmpHistoryRow, std::string id; std::string title; std::int64_t modified = 0);

namespace omp_history {
LOA_VIEW_RECORD(Loading);
LOA_VIEW_RECORD(Ready, std::vector<OmpHistoryRow> rows);
LOA_VIEW_RECORD(Failed, std::string message);
} // namespace omp_history

using OmpHistory = std::variant<omp_history::Loading, omp_history::Ready, omp_history::Failed>;

// `SaveSettings` stores the settings and, unless `ideas` is `std::nullopt`, the edited ideas notes
// (refused when the file changed outside since it was loaded); `ReloadIdeas` drops that edit.
// `SetExcluded` answers with a fresh overview. `OpenOmpHistory`/`DeleteOmpHistory` name an OMP
// terminal conversation by native id (deleting keeps Loa's imported copies). `ChangeFolder` shows
// a folder dialog at `current`. `Delete` keeps the project's sessions.
namespace intent {
LOA_VIEW_RECORD(SaveSettings, std::string project; ProjectSettings settings; std::optional<std::string> ideas);
LOA_VIEW_RECORD(ReloadIdeas);
LOA_VIEW_RECORD(SetExcluded, std::string session; bool excluded = false);
LOA_VIEW_RECORD(OpenSession, std::string session);
LOA_VIEW_RECORD(OpenOmpHistory, std::string id);
LOA_VIEW_RECORD(DeleteOmpHistory, std::string id);
LOA_VIEW_RECORD(NewChat, std::string project; std::optional<std::string> cwd);
LOA_VIEW_RECORD(ChangeFolder, std::string project; std::optional<std::string> current);
LOA_VIEW_RECORD(Delete, std::string project);
} // namespace intent

using Intent = std::variant<intent::SaveSettings, intent::ReloadIdeas, intent::SetExcluded, intent::OpenSession,
                            intent::OpenOmpHistory, intent::DeleteOmpHistory, intent::NewChat, intent::ChangeFolder,
                            intent::Delete>;

// The New project screen: `ChooseFolder` opens a folder dialog there; `Create` failures are answered on the screen.
namespace create_intent {
LOA_VIEW_RECORD(ChooseFolder, std::string folder);
LOA_VIEW_RECORD(Create, std::string name; ProjectSettings settings);
LOA_VIEW_RECORD(Cancel);
} // namespace create_intent

using CreateIntent = std::variant<create_intent::ChooseFolder, create_intent::Create, create_intent::Cancel>;

} // namespace loa::view::settings::projects
