#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/surfaces/docs/format.hpp"

namespace loa::surfaces::docs {

namespace xlsx {
inline constexpr std::uint32_t MAX_ROWS = 1'048'576;
inline constexpr std::uint32_t MAX_COLUMNS = 16'384;
inline constexpr std::uint32_t RENDER_ROWS = 50;
inline constexpr std::uint32_t RENDER_COLUMNS = 20;
inline constexpr float COLUMN_WIDTH = 64.0F;
inline constexpr float ROW_HEIGHT = 20.0F;
inline constexpr float ROW_HEADER_WIDTH = 40.0F;
inline constexpr float CELL_PADDING = 3.0F;

[[nodiscard]] std::string column_name(std::uint32_t col);
[[nodiscard]] std::string address(std::uint32_t row, std::uint32_t col);
[[nodiscard]] std::string general(double v);
} // namespace xlsx

inline constexpr std::uint64_t MAX_BLOCK_CELLS = 10'000;

struct SheetInfo {
    std::string name;
    std::uint32_t rows = 0;
    std::uint32_t columns = 0;
    std::optional<std::string> start;
    friend bool operator==(const SheetInfo&, const SheetInfo&) = default;
};

struct Cell {
    template <typename T, int Kind>
    struct Of {
        T value{};
        friend bool operator==(const Of&, const Of&) = default;
    };
    template <int Kind>
    struct Time {
        std::optional<double> serial;
        std::string iso;
        friend bool operator==(const Time&, const Time&) = default;
    };
    struct Empty {
        friend bool operator==(const Empty&, const Empty&) = default;
    };
    using String = Of<std::string, 0>;
    using Float = Of<double, 1>;
    using Int = Of<std::int64_t, 2>;
    using Bool = Of<bool, 3>;
    using Error = Of<std::string, 4>;
    using DateTime = Time<0>;
    using Duration = Time<1>;

    std::variant<Empty, String, Float, Int, Bool, Error, DateTime, Duration> v;
    friend bool operator==(const Cell&, const Cell&) = default;
};

struct CellOut {
    std::string address;
    Cell value;
    std::optional<std::string> formula;
    friend bool operator==(const CellOut&, const CellOut&) = default;
};

struct CellBlock {
    std::string sheet;
    std::string range;
    std::vector<std::vector<CellOut>> rows;
    friend bool operator==(const CellBlock&, const CellBlock&) = default;
};

class XlsxDoc final : public Paged {
  public:
    [[nodiscard]] static Result<std::unique_ptr<XlsxDoc>> parse(std::span<const std::uint8_t> bytes);
    ~XlsxDoc() override;

    [[nodiscard]] std::vector<SheetInfo> sheets() const;
    [[nodiscard]] Result<CellBlock> cells(std::optional<std::string_view> sheet, std::string_view range) const;

    [[nodiscard]] std::size_t page_count() const override;
    [[nodiscard]] Result<PageSize> page_size(std::size_t index) const override;
    [[nodiscard]] Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const override;
    [[nodiscard]] std::optional<Result<json::Value>> query(const DataQuery& query) const override;

    struct Impl;

  private:
    explicit XlsxDoc(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::surfaces::docs
