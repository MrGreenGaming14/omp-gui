#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "loa/surfaces/docs/format.hpp"

namespace loa::surfaces::docs {

class PdfDoc final : public Paged {
  public:
    [[nodiscard]] static Result<std::unique_ptr<PdfDoc>> parse(std::span<const std::uint8_t> bytes);
    ~PdfDoc() override;

    [[nodiscard]] std::vector<std::string> text() const;

    [[nodiscard]] std::size_t page_count() const override;
    [[nodiscard]] Result<PageSize> page_size(std::size_t index) const override;
    [[nodiscard]] Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const override;
    [[nodiscard]] std::optional<Result<json::Value>> query(const DataQuery& query) const override;

    struct Impl;

  private:
    explicit PdfDoc(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::surfaces::docs
