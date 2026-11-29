#pragma once

// Shared test fixture (`loa::core_testkit`): a fluent session DOM builder.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/core/dom.hpp"

namespace loa::core::testkit {

// Fluent session tree builder. Each call adds one node under the latest
// fitting parent and records it as `last`. Fixture errors abort the test.
class DomFixture {
  public:
    // A `<session id="s1" harness="omp" node="k" created=1>`.
    [[nodiscard]] static DomFixture new_session();

    // Inserts any node; aborts when the schema refuses it.
    NodeId add(NodeId parent, ElementKind kind, Attrs attrs = {}, std::string_view text = {});
    DomFixture& commit(Draft draft);
    DomFixture& turn();
    DomFixture& message(Role role, std::string_view text);
    DomFixture& call(std::string_view tool, Attrs attrs = {});
    // A decision under the latest call, else the latest turn.
    DomFixture& decision(DecisionKind kind);
    DomFixture& job(JobKind kind);
    [[nodiscard]] Dom build() const { return dom; }

    Dom dom;
    NodeId session;
    NodeId last;

  private:
    NodeId need_turn();
    std::optional<NodeId> turn_;
    std::optional<NodeId> call_;
};

} // namespace loa::core::testkit
