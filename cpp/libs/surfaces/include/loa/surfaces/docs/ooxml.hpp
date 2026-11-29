#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <pugixml.hpp>

#include "loa/surfaces/docs/format.hpp"

namespace loa::surfaces::docs::ooxml {

inline constexpr std::uint64_t MAX_PART_BYTES = std::uint64_t{512} << 20;

template <typename T>
using XmlResult = std::expected<T, std::string>;

struct Rel {
    std::string id;
    std::string kind;
    std::string target;
};

class Package {
  public:
    [[nodiscard]] static Result<Package> open(std::span<const std::uint8_t> bytes, Format format);

    Package(Package&&) noexcept;
    Package& operator=(Package&&) noexcept;
    Package(const Package&) = delete;
    Package& operator=(const Package&) = delete;
    ~Package();

    [[nodiscard]] Format format() const noexcept { return format_; }
    [[nodiscard]] DocsError invalid(std::string message) const { return DocsError::invalid(format_, std::move(message)); }

    [[nodiscard]] Result<std::optional<std::vector<std::uint8_t>>> read(std::string_view name);

    template <typename T, typename F>
    [[nodiscard]] Result<std::optional<T>> parsed(std::string_view name, F&& parse) {
        auto xml = read_xml(name);
        if (!xml) return std::unexpected(std::move(xml.error()));
        if (!*xml) return std::optional<T>{};
        XmlResult<T> out = std::forward<F>(parse)(std::string_view(**xml));
        if (!out) return std::unexpected(invalid(std::string(name) + ": " + out.error()));
        return std::optional<T>(std::move(*out));
    }

    [[nodiscard]] Result<std::vector<Rel>> rels(std::string_view part);

  private:
    struct Impl;
    Package(std::unique_ptr<Impl> impl, Format format) noexcept;
    [[nodiscard]] Result<std::optional<std::string>> read_xml(std::string_view name);

    std::unique_ptr<Impl> impl_;
    Format format_;
};

[[nodiscard]] std::string resolve_target(std::string_view source, std::string_view target);

[[nodiscard]] XmlResult<std::unique_ptr<pugi::xml_document>> xml_reader(std::string_view xml);

[[nodiscard]] std::string_view local_name(const pugi::xml_node& node);
[[nodiscard]] std::string_view local_name(const pugi::xml_attribute& attr);
[[nodiscard]] std::string_view prefix(const pugi::xml_attribute& attr);

[[nodiscard]] XmlResult<void> each_element(std::string_view xml,
                                           const std::function<XmlResult<void>(const pugi::xml_node&)>& f);

[[nodiscard]] std::optional<std::string_view> find_attr(const pugi::xml_node& e,
                                                        const std::function<bool(const pugi::xml_attribute&)>& matches);
[[nodiscard]] std::optional<std::string_view> attr(const pugi::xml_node& e, std::string_view local);
[[nodiscard]] XmlResult<std::optional<double>> num_attr(const pugi::xml_node& e, std::string_view local);

} // namespace loa::surfaces::docs::ooxml
