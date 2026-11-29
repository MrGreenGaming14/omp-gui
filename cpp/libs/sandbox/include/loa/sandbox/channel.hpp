#pragma once

// Byte streams to and from a stub, and the host side errors.

#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "loa/runtime/error.hpp"

namespace loa::sandbox {

template <typename T = void>
using Result = std::expected<T, loa::Error>;

// The sandbox errors; `message()` is the user-visible text.
namespace error {
[[nodiscard]] loa::Error stub(std::string message);                                     // "sandbox: <message>"
[[nodiscard]] loa::Error disconnected();                                                // "the sandbox stub disconnected"
[[nodiscard]] loa::Error provider(std::string_view provider, std::string message);      // "<provider>: <message>"
[[nodiscard]] loa::Error isolation(std::string message);                                // "isolation: <message>"
[[nodiscard]] loa::Error args(std::string message);                                     // "invalid arguments: <message>"
[[nodiscard]] loa::Error settings(std::string message);                                 // "invalid sandbox settings: <message>"
[[nodiscard]] loa::Error no_provider(std::string_view kind);                            // "no provider for sandbox kind `<kind>`"
[[nodiscard]] loa::Error os(std::string_view what, int err);                            // "<what>: <strerror> (os error N)"
} // namespace error

class ByteReader {
  public:
    virtual ~ByteReader() = default;
    // Reads at most `buf.size()` bytes; 0 is the end of the stream.
    [[nodiscard]] virtual Result<std::size_t> read(std::span<char> buf) = 0;
};

class ByteWriter {
  public:
    virtual ~ByteWriter() = default;
    [[nodiscard]] virtual Result<> write_all(std::string_view bytes) = 0;
    // Ends the stream for the other side.
    [[nodiscard]] virtual Result<> shutdown() = 0;
};

// Owned file descriptors, closed on destruction (or `shutdown`).
class FdReader final : public ByteReader {
  public:
    explicit FdReader(int fd) noexcept : fd_(fd) {}
    ~FdReader() override;
    FdReader(const FdReader&) = delete;
    FdReader& operator=(const FdReader&) = delete;
    [[nodiscard]] Result<std::size_t> read(std::span<char> buf) override;
    [[nodiscard]] int fd() const noexcept { return fd_; }

  private:
    int fd_;
};

class FdWriter final : public ByteWriter {
  public:
    explicit FdWriter(int fd) noexcept : fd_(fd) {}
    ~FdWriter() override { (void)shutdown(); }
    FdWriter(const FdWriter&) = delete;
    FdWriter& operator=(const FdWriter&) = delete;
    [[nodiscard]] Result<> write_all(std::string_view bytes) override;
    [[nodiscard]] Result<> shutdown() override;

  private:
    int fd_;
};

struct Channel {
    std::unique_ptr<ByteReader> reader;
    std::unique_ptr<ByteWriter> writer;
};

} // namespace loa::sandbox
