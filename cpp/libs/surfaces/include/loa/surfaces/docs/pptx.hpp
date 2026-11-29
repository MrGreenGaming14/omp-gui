#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "loa/surfaces/docs/format.hpp"

namespace loa::surfaces::docs {

enum class ShapeKind : std::uint8_t { Text, Picture, Table, Other };

struct ParaStyle {
    std::optional<float> size;
    bool bold = false;
    friend bool operator==(const ParaStyle&, const ParaStyle&) = default;
};

struct Shape {
    std::string name;
    ShapeKind kind = ShapeKind::Other;
    std::optional<std::string> placeholder;
    float x = 0, y = 0, width = 0, height = 0;
    std::vector<std::string> paragraphs;
    std::optional<std::string> image;
    std::vector<ParaStyle> styles;

    [[nodiscard]] json::Value to_json() const;
    friend bool operator==(const Shape&, const Shape&) = default;
};

struct Slide {
    std::size_t index = 0;
    std::optional<std::string> title;
    std::vector<std::string> body;
    std::optional<std::string> notes;
    std::vector<Shape> shapes;

    [[nodiscard]] json::Value to_json() const;
    friend bool operator==(const Slide&, const Slide&) = default;
};

class PptxDoc final : public Paged {
  public:
    [[nodiscard]] static Result<std::unique_ptr<PptxDoc>> parse(std::span<const std::uint8_t> bytes);

    [[nodiscard]] std::string text() const;
    [[nodiscard]] const PageSize& size() const noexcept { return size_; }
    [[nodiscard]] const std::vector<Slide>& slides() const noexcept { return slides_; }

    [[nodiscard]] std::size_t page_count() const override { return slides_.size(); }
    [[nodiscard]] Result<PageSize> page_size(std::size_t index) const override;
    [[nodiscard]] Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const override;
    [[nodiscard]] std::optional<Result<json::Value>> query(const DataQuery& query) const override;

  private:
    PptxDoc() = default;
    PageSize size_;
    std::vector<Slide> slides_;
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> media_;
};

} // namespace loa::surfaces::docs
