#include "loa/app/view/settings/models.hpp"

#include <utility>
#include <variant>

namespace loa::app::view::settings {

namespace {

template <class... Fs>
struct Overloaded : Fs... {
    using Fs::operator()...;
};

} // namespace

::loa::view::settings::models::LoginUpdate login_update_to_view(::loa::contracts::LoginUpdate update) {
    namespace c = ::loa::contracts::login;
    namespace v = ::loa::view::settings::models::login_update;
    using Out = ::loa::view::settings::models::LoginUpdate;
    return visit(Overloaded{
                     [](c::Url& u) -> Out { return v::Url{std::move(u.url), std::move(u.launch_url), std::move(u.instructions)}; },
                     [](c::Progress& p) -> Out { return v::Progress{std::move(p.text)}; },
                     [](c::Prompt& p) -> Out { return v::Prompt{std::move(p.message), std::move(p.placeholder)}; },
                     [](c::Succeeded& s) -> Out { return v::Succeeded{std::move(s.account)}; },
                     [](c::Failed& f) -> Out { return v::Failed{std::move(f.reason)}; },
                     [](c::Cancelled&) -> Out { return v::Cancelled{}; },
                 },
                 update);
}

} // namespace loa::app::view::settings
