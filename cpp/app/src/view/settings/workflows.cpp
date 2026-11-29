#include "loa/app/view/settings/workflows.hpp"

#include <type_traits>
#include <utility>
#include <variant>

namespace loa::app::view::settings {

namespace domain = ::loa::settings::models::workflows;
namespace shown = ::loa::view::settings::workflows;

shown::Workflow to_view(const domain::Workflow& workflow) {
    shown::Workflow out{.role = workflow.role, .models = {}, .rules = shown::rules::None{}};
    out.models.reserve(workflow.models.size());
    for (const auto& model : workflow.models) out.models.push_back(model.to_string());
    const domain::Rules& rules = workflow.rules;
    switch (rules.kind) {
    case domain::Rules::Kind::Managed: {
        out.rules = shown::rules::Managed{rules.name, rules.allowed, rules.disallowed, rules.notes, rules.fields};
        break;
    }
    case domain::Rules::Kind::External: out.rules = shown::rules::External{rules.text}; break;
    case domain::Rules::Kind::HandWritten: out.rules = shown::rules::HandWritten{rules.text}; break;
    case domain::Rules::Kind::None: break;
    }
    return out;
}

::loa::settings::models::Result<domain::Workflow> from_view(shown::Workflow workflow) {
    domain::Workflow out{.role = std::move(workflow.role), .models = {}, .rules = domain::Rules::none()};
    out.models.reserve(workflow.models.size());
    for (const auto& model : workflow.models) {
        auto selector = ::loa::settings::models::selector::Selector::parse(model);
        if (!selector) return std::unexpected(std::move(selector.error()));
        out.models.push_back(std::move(*selector));
    }
    out.rules = visit(
        [](auto&& rules) -> domain::Rules {
            using R = std::decay_t<decltype(rules)>;
            if constexpr (std::is_same_v<R, shown::rules::Managed>) {
                return domain::Rules::managed(std::move(rules.name), std::move(rules.allowed), std::move(rules.disallowed), std::move(rules.notes),
                                              std::move(rules.fields));
            } else if constexpr (std::is_same_v<R, shown::rules::External>) {
                return domain::Rules::external(std::move(rules.text));
            } else if constexpr (std::is_same_v<R, shown::rules::HandWritten>) {
                return domain::Rules::hand_written(std::move(rules.text));
            } else {
                return domain::Rules::none();
            }
        },
        std::move(workflow.rules));
    return out;
}

} // namespace loa::app::view::settings
