#pragma once

// The out-of-line members of `loa::runtime::Thin`. Include this only from the one `.cpp` that
// instantiates a message family: `LOA_THIN_INSTANTIATE(app::Message);` (below). Their bodies are
// written out rather than `= default`, which GCC rejects for explicitly instantiated members.

#include "loa/runtime/thin.hpp"

namespace loa::runtime {

template <typename... Ts>
Thin<Ts...>::Thin()
    requires std::is_default_constructible_v<std::variant_alternative_t<0, Variant>>
{}

template <typename... Ts>
Thin<Ts...>::Thin(const Thin& other)
    requires(std::is_copy_constructible_v<Ts> && ...)
    : v_(other.v_) {}

template <typename... Ts>
Thin<Ts...>::Thin(Thin&& other) noexcept : v_(std::move(other.v_)) {}

template <typename... Ts>
Thin<Ts...>& Thin<Ts...>::operator=(const Thin& other)
    requires(std::is_copy_constructible_v<Ts> && ...)
{
    v_ = other.v_;
    return *this;
}

template <typename... Ts>
Thin<Ts...>& Thin<Ts...>::operator=(Thin&& other) noexcept {
    v_ = std::move(other.v_);
    return *this;
}

template <typename... Ts>
Thin<Ts...>::~Thin() {}

template <typename... Ts>
bool Thin<Ts...>::operator==(const Thin& other) const
    requires(std::equality_comparable<Ts> && ...)
{
    return v_ == other.v_;
}

} // namespace loa::runtime

// Compiles `Thin` family `M`'s copy, move and destroy in this TU (`M` may be the alias).
#define LOA_THIN_INSTANTIATE(M)                                                                                        \
    template M::Thin(const M&);                                                                                        \
    template M::Thin(M&&) noexcept;                                                                                    \
    template M& M::operator=(const M&);                                                                                \
    template M& M::operator=(M&&) noexcept;                                                                            \
    template M::~Thin()
// Also its default constructor (the first alternative, default-constructed) ...
#define LOA_THIN_INSTANTIATE_DEFAULT(M) template M::Thin()
// ... and `==`.
#define LOA_THIN_INSTANTIATE_EQ(M) template bool M::operator==(const M&) const
