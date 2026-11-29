#include "loa/runtime/fd.hpp"

#include <unistd.h>

namespace loa::runtime {

void close_fd(int& fd) noexcept {
    if (fd >= 0) ::close(std::exchange(fd, -1));
}

} // namespace loa::runtime
