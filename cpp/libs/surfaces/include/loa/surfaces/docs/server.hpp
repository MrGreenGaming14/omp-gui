#pragma once

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "loa/contracts/surface.hpp"
#include "loa/surfaces/docs/format.hpp"

namespace loa::surfaces::docs {

inline constexpr std::string_view SERVER_NAME = "docs";

namespace cs = loa::contracts::surface;
using loa::contracts::Awaitable;

class DocSurface final : public cs::Surface, public std::enable_shared_from_this<DocSurface> {
  public:
    DocSurface(cs::SurfaceUri uri, std::string name, std::filesystem::path path, Format format, Fonts fonts,
               cs::Bytes bytes, std::unique_ptr<Paged> parsed);

    [[nodiscard]] const cs::SurfaceUri& uri() const noexcept { return uri_; }
    [[nodiscard]] Format format() const noexcept { return format_; }
    [[nodiscard]] const Paged& parsed() const noexcept { return *parsed_; }

    [[nodiscard]] Awaitable<Result<json::Value>> data(DataQuery query);
    [[nodiscard]] Result<json::Value> answer(const DataQuery& query) const;

    [[nodiscard]] cs::SurfaceInfo info() const override;
    [[nodiscard]] cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override;
    [[nodiscard]] Awaitable<cs::Result<void>> request_keyframe() override;
    [[nodiscard]] Awaitable<cs::Result<void>> input(cs::InputEvent event) override;
    [[nodiscard]] Awaitable<cs::Result<cs::Document>> document() override;
    [[nodiscard]] Awaitable<cs::Result<cs::Bytes>> screenshot() override;

  private:
    [[nodiscard]] cs::SurfaceError mode_error() const;

    cs::SurfaceUri uri_;
    std::string name_;
    std::filesystem::path path_;
    Format format_;
    Fonts fonts_;
    cs::Bytes bytes_;
    std::unique_ptr<Paged> parsed_;
};

class DocsServer {
  public:
    explicit DocsServer(Fonts fonts);

    [[nodiscard]] Awaitable<Result<std::shared_ptr<DocSurface>>> open_file(std::filesystem::path path);
    [[nodiscard]] Result<std::shared_ptr<DocSurface>> open_file_blocking(const std::filesystem::path& path);

    void close(const cs::SurfaceUri& uri);
    [[nodiscard]] Result<std::shared_ptr<DocSurface>> surface(const cs::SurfaceUri& uri) const;

  private:
    Fonts fonts_;
    std::atomic<std::uint64_t> next_id_{1};
    mutable std::mutex mutex_;
    std::map<cs::SurfaceUri, std::shared_ptr<DocSurface>> surfaces_;
};

} // namespace loa::surfaces::docs
