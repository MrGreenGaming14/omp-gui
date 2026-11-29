#pragma once

// The agents screen: omp agent definitions found on disk and the form that builds one. The app
// checks a form's fields; the screen shows the `FieldError`s next to their fields.

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/settings/models/agents.hpp"
#include "loa/view/version.hpp"

namespace loa::view::settings::agents {

using ::loa::settings::models::agents::AgentSource;
using ::loa::settings::models::agents::ModelSpec;

// The parts of a definition the form edits; `std::nullopt` leaves the key out, so omp's default
// applies. `body` is the agent's system prompt.
LOA_VIEW_RECORD(AgentFields, std::string name; std::string description; std::optional<ModelSpec> model;
                std::optional<std::string> thinking_level; std::optional<std::vector<std::string>> tools;
                std::optional<std::vector<std::string>> spawns; std::string body);

LOA_VIEW_RECORD(AgentEntry, std::filesystem::path path; AgentSource source = AgentSource::User; bool enabled = false;
                AgentFields fields);

// `models` are `provider/model` ids and role aliases such as `@slow`; `tools_note` says where
// the tool list comes from when it isn't omp's own.
LOA_VIEW_RECORD(Choices, std::vector<std::string> models; std::vector<std::string> thinking_levels;
                std::vector<std::string> tools; std::optional<std::string> tools_note);

// A problem with one field (`"form"` for the form as a whole).
LOA_VIEW_RECORD(FieldError, std::string_view field; std::string message);

// The form as the app writes it: `base` is the listed file it was filled from (whose keys the
// form has no field for are kept), `editing` the file it edits (`std::nullopt` for new or copy).
LOA_VIEW_RECORD(Draft, AgentFields fields; std::optional<std::filesystem::path> base;
                std::optional<std::filesystem::path> editing);

// `Check` answers with the draft's errors; `Save` also writes it when clean (back to the edited
// file or a new one in the user agents folder); `Replace` overwrites `path` once confirmed;
// `Toggle` flips enabled.
namespace intent {
LOA_VIEW_RECORD(Check, Draft draft);
LOA_VIEW_RECORD(Save, Draft draft);
LOA_VIEW_RECORD(Replace, Draft draft; std::filesystem::path path);
LOA_VIEW_RECORD(Toggle, std::filesystem::path path);
LOA_VIEW_RECORD(Delete, std::filesystem::path path);
LOA_VIEW_RECORD(Close);
} // namespace intent

using Intent = std::variant<intent::Check, intent::Save, intent::Replace, intent::Toggle, intent::Delete, intent::Close>;

} // namespace loa::view::settings::agents
