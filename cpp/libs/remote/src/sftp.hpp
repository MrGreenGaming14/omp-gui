#pragma once

// Internal: an SFTP v3 client over a libssh session channel, speaking the raw protocol so
// `posix-rename@openssh.com` replaces are available.

#include <libssh/libssh.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "loa/remote/error.hpp"
#include "loa/remote/service.hpp"

namespace loa::remote::detail {

struct Link;

// SFTP file attributes; absent fields are `nullopt`.
struct FileAttributes {
    std::optional<std::uint64_t> size;
    std::optional<std::uint32_t> uid;
    std::optional<std::uint32_t> gid;
    std::optional<std::uint32_t> permissions;
    std::optional<std::uint32_t> atime;
    std::optional<std::uint32_t> mtime;

    [[nodiscard]] bool is_type(std::uint32_t bits) const noexcept { return permissions && (*permissions & 0170000) == bits; }
    [[nodiscard]] bool is_symlink() const noexcept { return is_type(0120000); }
    [[nodiscard]] bool is_dir() const noexcept { return is_type(0040000); }
    [[nodiscard]] bool is_regular() const noexcept { return is_type(0100000); }
};

// Whether the error is the server answering (the channel still works).
[[nodiscard]] inline bool is_server_status(const Error& e) noexcept {
    return e.kind() == ErrorKind::sftp && e.reason().starts_with("status:");
}

class Sftp {
  public:
    [[nodiscard]] static Result<std::shared_ptr<Sftp>> open(std::shared_ptr<Link> link, const std::string& host);
    ~Sftp();
    Sftp(const Sftp&) = delete;
    Sftp& operator=(const Sftp&) = delete;

    // The server's canonical absolute path, symlinks resolved.
    [[nodiscard]] Result<std::string> realpath(const std::string& path);
    // `stat` (follow links) or `lstat`, with "no such file" as `nullopt`.
    [[nodiscard]] Result<std::optional<FileAttributes>> stat(const std::string& path, bool follow);
    // Reads a whole file, refusing files over `max` bytes.
    [[nodiscard]] Result<std::string> read(const std::string& path, std::uint64_t max);
    // Lists a directory, sorted, without `.` and `..`.
    [[nodiscard]] Result<std::vector<std::pair<std::string, FileAttributes>>> list(const std::string& path);
    // Replaces `path` with `data`, atomically when the server allows, keeping permission bits.
    [[nodiscard]] Result<WriteMode> write(const std::string& path, std::string_view data);

    struct Reply;

  private:
    Sftp(std::shared_ptr<Link> link, ssh_channel channel, std::string host) : link_(std::move(link)), channel_(channel), host_(std::move(host)) {}

    // Sends a packet and receives the next one (`mu_` held).
    Result<std::string> exchange(const std::string& packet);
    // One request for `what path`: a reply of type `want`, or a status listed in `pass`; other
    // statuses and replies are errors.
    Result<Reply> call(std::uint8_t type, const std::string& body, std::string_view what, std::string_view path, std::uint8_t want,
                       std::initializer_list<std::uint32_t> pass = {});
    // `call` for a reply whose body starts with a string (a handle, data).
    Result<std::string> call_string(std::uint8_t type, const std::string& body, std::string_view what, std::string_view path,
                                    std::uint8_t want);

    std::shared_ptr<Link> link_;
    ssh_channel channel_;
    std::string host_;
    bool posix_rename_ = false;
    std::mutex mu_;
    std::uint32_t next_id_ = 0;
    std::string inbox_;
};

} // namespace loa::remote::detail
