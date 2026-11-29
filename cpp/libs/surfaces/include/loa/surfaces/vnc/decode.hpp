#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/surfaces/pixels.hpp"
#include "loa/surfaces/vnc/vnc.hpp"

namespace loa::surfaces::vnc {

inline constexpr std::uint32_t MAX_ZRLE = 64U << 20U;

class Reader {
  public:
    using Source = std::function<loa::contracts::Awaitable<RfbResult<std::size_t>>(std::span<std::uint8_t> buf)>;

    explicit Reader(std::span<const std::uint8_t> data);
    Reader(Source source, std::size_t capacity);

    [[nodiscard]] std::size_t remaining() const noexcept { return end_ - pos_; }

    loa::contracts::Awaitable<void> read_exact(std::span<std::uint8_t> out);
    loa::contracts::Awaitable<std::uint8_t> u8();
    loa::contracts::Awaitable<std::uint16_t> u16();
    loa::contracts::Awaitable<std::uint32_t> u32();
    loa::contracts::Awaitable<std::int32_t> i32();
    loa::contracts::Awaitable<void> skip(std::uint64_t len);

  private:
    loa::contracts::Awaitable<void> refill();

    Source source_;
    std::vector<std::uint8_t> storage_;
    const std::uint8_t* data_ = nullptr;
    std::size_t pos_ = 0;
    std::size_t end_ = 0;
};

struct Update {
    enum class Kind : std::uint8_t {
        Blit,
        Copy,
        Resize,
        Cursor,
    };

    Kind kind = Kind::Blit;
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    vnc::Cursor cursor;

    friend bool operator==(const Update&, const Update&) = default;
};

[[nodiscard]] constexpr bool is_pseudo(std::int32_t encoding) { return encoding < 0; }

[[nodiscard]] std::vector<std::int32_t> encodings();

class Decoders {
  public:
    Decoders();
    ~Decoders();
    Decoders(const Decoders&) = delete;
    Decoders& operator=(const Decoders&) = delete;

    [[nodiscard]] bool supports(std::int32_t encoding) const;
    [[nodiscard]] loa::contracts::Awaitable<RfbResult<Update>> decode(std::int32_t encoding, Rect r, Reader& rd);

    RgbaImage scratch;

  private:
    struct Zlib;
    std::unique_ptr<Zlib> zlib_;
    std::vector<std::uint8_t> zbuf_;
    std::vector<std::uint8_t> zout_;
};

loa::contracts::Awaitable<Rect> read_rect(Reader& rd);

} // namespace loa::surfaces::vnc
