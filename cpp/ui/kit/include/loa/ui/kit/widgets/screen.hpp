#pragma once

// The component conventions screens implement (Qt-free, so screen state headers stay out of Qt).
// Port of `loa-ui-kit/src/widgets/mod.rs`.

#include <optional>
#include <utility>
#include <variant>

namespace loa::ui::kit::widgets {

// The message convention of screen modules: handled locally, or emitted to the app.
template <typename L, typename E> struct Msg {
    std::variant<L, E> v;
    static Msg local(L l) { return {std::variant<L, E>(std::in_place_index<0>, std::move(l))}; }
    // Rust `Msg::Emit` (`emit` is a Qt macro).
    static Msg event(E e) { return {std::variant<L, E>(std::in_place_index<1>, std::move(e))}; }
    friend bool operator==(const Msg&, const Msg&) = default;
};

// A screen over `Msg`: `reduce` applies local messages, `guard` admits events the view emits
// directly while they still hold for the current state.
template <typename L, typename E> class Screen {
  public:
    virtual ~Screen() = default;
    virtual std::optional<E> reduce(L m) = 0;
    [[nodiscard]] virtual bool guard(const E& e) const = 0;
    std::optional<E> update(Msg<L, E> m) {
        if (m.v.index() == 0) return reduce(std::get<0>(std::move(m.v)));
        auto e = std::get<1>(std::move(m.v));
        if (guard(e)) return e;
        return std::nullopt;
    }
};

} // namespace loa::ui::kit::widgets
