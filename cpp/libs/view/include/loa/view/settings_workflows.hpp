#pragma once

// Workflows, their editable rules, and intents from the workflows screen.

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/settings/models/workflows.hpp"
#include "loa/view/version.hpp"

namespace loa::view::settings::workflows {

using ::loa::settings::models::workflows::ManagedFields;
using ::loa::settings::models::workflows::RoutingNote;
using ::loa::settings::models::workflows::RuleBlock;

// `External` is a marker-delimited body the structured editor can't represent.
namespace rules {
LOA_VIEW_RECORD(Managed, std::string name; std::vector<std::string> allowed; std::vector<std::string> disallowed;
                std::string notes; ManagedFields fields);
LOA_VIEW_RECORD(External, std::string text);
LOA_VIEW_RECORD(HandWritten, std::string text);
LOA_VIEW_RECORD(None);
} // namespace rules

using Rules = std::variant<rules::None, rules::Managed, rules::External, rules::HandWritten>;

LOA_VIEW_RECORD(Workflow, std::string role; std::vector<std::string> models; Rules rules);
LOA_VIEW_RECORD(Draft, Workflow workflow);
LOA_VIEW_RECORD(AgentInfo, std::string name; bool enabled = false);
LOA_VIEW_RECORD(FieldError, std::string_view field; std::string message);

namespace error {
LOA_VIEW_RECORD(ChangedOnDisk);
LOA_VIEW_RECORD(Message, std::string message);
} // namespace error

using Error = std::variant<error::ChangedOnDisk, error::Message>;

namespace intent {
LOA_VIEW_RECORD(Open, std::string role);
LOA_VIEW_RECORD(New);
LOA_VIEW_RECORD(Save, Draft draft; std::optional<std::string> previous_role);
LOA_VIEW_RECORD(Delete, std::string role);
LOA_VIEW_RECORD(Reload);
LOA_VIEW_RECORD(Close);
} // namespace intent

using Intent = std::variant<intent::Open, intent::New, intent::Save, intent::Delete, intent::Reload, intent::Close>;

} // namespace loa::view::settings::workflows
