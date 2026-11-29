#pragma once

// The harnesses the runtime can route sessions to.

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/account.hpp"
#include "loa/contracts/availability.hpp"
#include "loa/contracts/harness.hpp"

namespace loa::app_runtime {

// One harness as the picker and the Harnesses tab list it.
struct Harness {
    std::string id;
    std::string label;
    // Its probe found it ready.
    bool available = false;
    // Note beside it: why it can't run, or what the probe found.
    std::optional<std::string> detail;
    // Executable passed in `SessionConfig::executable`; `nullopt` lets the adapter run its default.
    std::optional<std::filesystem::path> executable;
    // The executable `[harness.executables]` names instead of the default.
    std::optional<std::filesystem::path> configured;
    // What the last probe found; `nullopt` until it answers.
    std::optional<contracts::Availability> availability;
    contracts::HarnessTraits traits;
    // What runs when nothing is configured (the server URL of a server harness).
    std::string_view program;
};

// Every harness the runtime knows, with their adapters.
struct Harnesses {
    contracts::Registry registry;
    std::vector<Harness> list;

    // Registers `adapter` and lists it as `harness` (`harness.id` is the adapter's `harness()`), replacing the
    // entry with its id.
    void add(std::shared_ptr<contracts::Adapter> adapter, Harness harness);

    void set_availability(std::string_view id, contracts::Availability availability);

    // Null unless harness `id` can start sessions here.
    [[nodiscard]] std::shared_ptr<contracts::Adapter> runnable(std::string_view id) const;

    [[nodiscard]] const Harness* get(std::string_view id) const;

    // The defaults for an unknown id.
    [[nodiscard]] contracts::HarnessTraits traits(std::string_view id) const;

    // The id itself when unknown.
    [[nodiscard]] std::string_view label(std::string_view id) const;

    // The harness whose model catalog and roles the models area shows (omp); empty when none is compiled in.
    [[nodiscard]] std::string_view roles_id() const;

    // The first harness with model roles (omp) when it can run, else the first that can.
    [[nodiscard]] std::optional<std::string> default_id() const;
};

} // namespace loa::app_runtime
