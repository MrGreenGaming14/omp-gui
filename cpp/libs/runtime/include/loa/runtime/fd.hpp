#pragma once

// POSIX file-descriptor ownership helpers.

#include <utility>

namespace loa::runtime {

// Closes `fd` when it is open and sets it to -1. Async-signal-safe.
void close_fd(int& fd) noexcept;

// Closes both ends of a pipe; each end set to -1.
inline void close_pair(int (&fds)[2]) noexcept {
    close_fd(fds[0]);
    close_fd(fds[1]);
}

// Closes a descriptor on scope exit.
struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int f) noexcept : fd(f) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& o) noexcept : fd(o.release()) {}
    Fd& operator=(Fd&& o) noexcept {
        if (this != &o) {
            close_fd(fd);
            fd = o.release();
        }
        return *this;
    }
    explicit operator bool() const noexcept { return fd >= 0; }
    ~Fd() { close_fd(fd); }
    int release() noexcept { return std::exchange(fd, -1); }
};

} // namespace loa::runtime
