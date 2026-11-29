#pragma once

// The Updates screen over the updater's status: products, gate reports, held updates and the
// peers that are behind.

#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "loa/settings/updates.hpp"
#include "loa/view/version.hpp"

namespace loa::view::settings::updates {

using ::loa::settings::Active;
using ::loa::settings::CheckResult;
using ::loa::settings::GateCheck;
using ::loa::settings::GateReport;
using ::loa::settings::HeldUpdate;
using ::loa::settings::HoldChoice;
using ::loa::settings::InstalledStatus;
using ::loa::settings::label;
using ::loa::settings::PeerStanding;
using ::loa::settings::ProductKind;
using ::loa::settings::ProtocolStatus;
using ::loa::settings::SignatureStatus;
using ::loa::settings::Standing;
using ::loa::settings::Verdict;
using Product = ::loa::settings::ProductStatus;

// The app's snapshot: `github_requests_left` in the current window when known, `now_unix` dates
// "checked 5m ago", and swaps wait while `turn_running`.
LOA_VIEW_RECORD(Data, std::vector<Product> products; std::optional<std::uint64_t> github_requests_left;
                std::vector<PeerStanding> peers; bool turn_running = false; std::uint64_t now_unix = 0);

// Every intent but `CheckAll` names a product id. `Stage` downloads the offer beside the version
// in use, `Gate` runs its checks, `Verify` checks an app release's signature, `Choose` answers a
// held update, `Swap` swaps in the pending version between turns, `Unpin` drops a pin.
namespace intent {
LOA_VIEW_RECORD(CheckAll);
LOA_VIEW_RECORD(Check, std::string product);
LOA_VIEW_RECORD(Stage, std::string product);
LOA_VIEW_RECORD(Gate, std::string product);
LOA_VIEW_RECORD(Verify, std::string product);
LOA_VIEW_RECORD(Choose, std::string product; HoldChoice choice = HoldChoice::Wait);
LOA_VIEW_RECORD(Swap, std::string product);
LOA_VIEW_RECORD(Rollback, std::string product);
LOA_VIEW_RECORD(Unpin, std::string product);
} // namespace intent

using Intent = std::variant<intent::CheckAll, intent::Check, intent::Stage, intent::Gate, intent::Verify,
                            intent::Choose, intent::Swap, intent::Rollback, intent::Unpin>;

} // namespace loa::view::settings::updates

// Versions show as their semver text.
template <>
struct std::formatter<loa::runtime::semver::Version> : std::formatter<std::string> {
    auto format(const loa::runtime::semver::Version& v, std::format_context& ctx) const {
        return std::formatter<std::string>::format(v.to_string(), ctx);
    }
};
