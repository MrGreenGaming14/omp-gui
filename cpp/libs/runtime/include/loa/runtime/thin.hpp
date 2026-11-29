#pragma once

// `Thin<Ts...>`: a `std::variant<Ts...>` whose copy, move, destroy and compare are compiled once,
// in the message family's own `.cpp`, instead of in every TU that passes a message along.
//
// A large message variant nests other variants (`app::Message` holds the composer, layout,
// palette, terminal, ... messages). Each TU that copied, moved or destroyed it used to
// instantiate the whole tree of `std::__detail::__variant` machinery again, about 30k weak
// symbols per app TU. `Thin` declares its special members here and defines them in
// `loa/runtime/thin_impl.hpp`, which only the family's `.cpp` includes, next to
// `LOA_THIN_INSTANTIATE(Family);`. Storage stays inline: no allocation per message.
//
// Construction stays `Message{msg::X{...}}`. Dispatch uses the free `visit`, `get_if`, `get` and
// `holds_alternative` below, found by argument-dependent lookup: write `visit(overloaded{...}, m)`
// rather than `std::visit(...)`. Each visit is instantiated where it is written, as before.

#include <concepts>
#include <cstddef>
#include <type_traits>
#include <utility>
#include <variant>

namespace loa::runtime {

template <typename... Ts>
class Thin {
  public:
    using Variant = std::variant<Ts...>;

    // From any alternative, exactly as `std::variant` would hold it.
    template <typename T>
        requires(std::same_as<std::remove_cvref_t<T>, Ts> || ...)
    Thin(T&& value) // NOLINT(google-explicit-constructor): implicit like `std::variant`
        : v_(std::in_place_type<std::remove_cvref_t<T>>, std::forward<T>(value)) {}
    template <typename T, typename... Args>
    explicit Thin(std::in_place_type_t<T> tag, Args&&... args) : v_(tag, std::forward<Args>(args)...) {}

    Thin()
        requires std::is_default_constructible_v<std::variant_alternative_t<0, Variant>>;
    Thin(const Thin& other)
        requires(std::is_copy_constructible_v<Ts> && ...);
    Thin(Thin&& other) noexcept;
    Thin& operator=(const Thin& other)
        requires(std::is_copy_constructible_v<Ts> && ...);
    Thin& operator=(Thin&& other) noexcept;
    ~Thin();

    [[nodiscard]] bool operator==(const Thin& other) const
        requires(std::equality_comparable<Ts> && ...);

    [[nodiscard]] std::size_t index() const noexcept { return v_.index(); }
    [[nodiscard]] Variant& variant() & noexcept { return v_; }
    [[nodiscard]] const Variant& variant() const& noexcept { return v_; }
    [[nodiscard]] Variant&& variant() && noexcept { return std::move(v_); }

  private:
    Variant v_;
};

template <typename T>
struct IsThin : std::false_type {};
template <typename... Ts>
struct IsThin<Thin<Ts...>> : std::true_type {};

template <typename F, typename M>
    requires IsThin<std::remove_cvref_t<M>>::value
decltype(auto) visit(F&& f, M&& message) {
    return std::visit(std::forward<F>(f), std::forward<M>(message).variant());
}

template <typename T, typename... Ts>
[[nodiscard]] T* get_if(Thin<Ts...>* message) noexcept {
    return message ? std::get_if<T>(&message->variant()) : nullptr;
}
template <typename T, typename... Ts>
[[nodiscard]] const T* get_if(const Thin<Ts...>* message) noexcept {
    return message ? std::get_if<T>(&message->variant()) : nullptr;
}
template <typename T, typename... Ts>
[[nodiscard]] T& get(Thin<Ts...>& message) {
    return std::get<T>(message.variant());
}
template <typename T, typename... Ts>
[[nodiscard]] const T& get(const Thin<Ts...>& message) {
    return std::get<T>(message.variant());
}
template <typename T, typename... Ts>
[[nodiscard]] T&& get(Thin<Ts...>&& message) {
    return std::get<T>(std::move(message).variant());
}
template <typename T, typename... Ts>
[[nodiscard]] bool holds_alternative(const Thin<Ts...>& message) noexcept {
    return std::holds_alternative<T>(message.variant());
}

} // namespace loa::runtime
