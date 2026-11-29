#pragma once

// File access shared by the journal, its snapshots and the store. Internals
// raise `Raised` and the public entry points turn it back into `JournalError`.

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "loa/bus/journal.hpp"

namespace loa::bus::detail {

struct Raised {
    JournalError error;
};

[[noreturn]] inline void raise(JournalError e) { throw Raised{std::move(e)}; }

// Runs `f`, catching a raised error.
template <class F>
auto guard(F&& f) -> JournalResult<std::invoke_result_t<F>> {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>) {
            f();
            return {};
        } else {
            return f();
        }
    } catch (Raised& r) {
        return std::unexpected(std::move(r.error));
    }
}

// The value of `r`, raising its error.
template <class T>
T take(JournalResult<T> r) {
    if (!r) raise(std::move(r.error()));
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

// `Io` for the OS error `err` at `path`, displayed as Rust's `io::Error`.
[[nodiscard]] JournalError io_error(const std::filesystem::path& path, int err);
[[noreturn]] void raise_io(const std::filesystem::path& path, int err = errno);
[[noreturn]] void raise_io(const std::filesystem::path& path, const loa::Error& err);

// The session's exclusive lock (`flock` on `dir/lock`), retried briefly so a
// forked child that has not exec'd yet doesn't read as another writer.
[[nodiscard]] Fd lock(const std::filesystem::path& dir);

// Truncates `path` to `len` and fsyncs it. Returns errno on failure.
[[nodiscard]] int truncate_file(const std::filesystem::path& path, std::uint64_t len);

struct Header {
    std::string session_id;
    std::optional<std::string> parent_session;
    std::optional<std::uint64_t> forked_at;
};

// Preamble plus the framed header record.
[[nodiscard]] frame::Bytes write_header(const Header& h);

// Encodes `patch` as one framed record into `buf`, replacing its contents.
void encode_record(const core::Patch& patch, frame::Bytes& buf);

// Reads records forward from a record boundary at `offset` (holding
// `next_seq`) up to `end`.
class RecordReader {
  public:
    RecordReader(const std::filesystem::path& path, std::uint64_t offset, std::uint64_t end, std::uint64_t next_seq);

    std::filesystem::path path;
    std::uint64_t offset, end, next_seq;

    [[nodiscard]] JournalError corrupt(std::string reason) const { return journal_error::Corrupt{path, offset, std::move(reason)}; }
    [[nodiscard]] frame::Frame read();
    // Decodes the whole record of `len` bytes just read and steps past it.
    [[nodiscard]] core::Patch accept(std::uint32_t len);
    // None at `end`.
    [[nodiscard]] std::optional<core::Patch> next_patch();
    // The next patch, which must be there for the journal to reach `target`.
    [[nodiscard]] core::Patch expect_patch(std::uint64_t target);

  private:
    std::unique_ptr<char[]> iobuf_;
    std::ifstream in_;
    frame::Bytes buf_;
};

// State of a journal file as found on disk; torn tails stop the scan,
// damage followed by real data raises `Corrupt`.
struct Recovered {
    std::string session_id;
    std::optional<Parent> parent;
    std::uint64_t data_start = 0;
    std::uint64_t file_len = 0;
    std::uint64_t end = 0;
    std::uint64_t last_seq = 0;
    std::optional<std::uint64_t> last_record;
    std::map<std::uint64_t, std::uint64_t> checkpoints;
    std::vector<snapshot::Meta> snapshots;
};

[[nodiscard]] Recovered recover(const std::filesystem::path& dir);

} // namespace loa::bus::detail
