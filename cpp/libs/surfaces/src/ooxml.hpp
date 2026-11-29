#pragma once

// The zip + XML walker shared by the DOCX, XLSX and PPTX readers (src/docs_*.cpp).

#include <pugixml.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "loa/runtime/error.hpp"

namespace loa::surfaces::docs::ooxml {

inline constexpr std::uint64_t MAX_PART_BYTES = std::uint64_t{512} << 20;

struct Rel {
    std::string id, kind, target; // target resolved against the source part
};

// A zip archive in memory. Errors are `Errc::parse`.
class Package {
  public:
    [[nodiscard]] static Result<Package> open(std::span<const std::uint8_t> bytes);
    Package(Package&&) noexcept;
    Package& operator=(Package&&) noexcept;
    ~Package();
    // None when the part is missing.
    [[nodiscard]] Result<std::optional<std::string>> read(std::string_view name);
    // None when the part is missing; parse errors carry the part name.
    [[nodiscard]] Result<std::unique_ptr<pugi::xml_document>> xml(std::string_view name);
    // Internal relationships of `part` (`<dir>/_rels/<file>.rels`), empty without a rels part.
    [[nodiscard]] Result<std::vector<Rel>> rels(std::string_view part);

  private:
    struct Impl;
    explicit Package(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] Result<std::unique_ptr<pugi::xml_document>> parse_xml(std::string_view xml);
// `target` relative to the directory of `source`; `/x` is package-absolute.
[[nodiscard]] std::string resolve_target(std::string_view source, std::string_view target);
[[nodiscard]] std::string_view local_name(const pugi::xml_node& node);
[[nodiscard]] std::string_view local_name(const pugi::xml_attribute& attr);
// The first attribute with local name `local`.
[[nodiscard]] std::optional<std::string_view> attr(const pugi::xml_node& e, std::string_view local);

// Thrown inside the readers and caught in `open_docx`/`open_xlsx`/`open_pptx`.
struct Failure {
    Error error;
};
[[noreturn]] inline void invalid(std::string msg) { throw Failure{Error(Errc::parse, std::move(msg))}; }
template <typename T> T take(Result<T> r) {
    if (!r) throw Failure{std::move(r.error())};
    return std::move(*r);
}

// Visits every element below `node` depth first; `f` returns whether to descend into it.
template <typename F>
void each(const pugi::xml_node& node, F&& f) {
    for (const auto& c : node.children())
        if (c.type() == pugi::node_element && f(c)) each(c, f);
}

} // namespace loa::surfaces::docs::ooxml
