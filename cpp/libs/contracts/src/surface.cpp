#include "loa/contracts/surface.hpp"

#include <algorithm>
#include <format>


namespace loa::contracts::surface {

Result<SurfaceUri> SurfaceUri::parse(std::string_view text) {
    std::string_view rest = text;
    if (rest.starts_with(SCHEME) && rest.substr(SCHEME.size()).starts_with("://")) {
        rest.remove_prefix(SCHEME.size() + 3);
        const auto slash = rest.find('/');
        if (slash != std::string_view::npos && slash != 0 && slash + 1 < rest.size())
            return SurfaceUri(std::string(text));
    }
    return fail(Errc::parse, "`" + std::string(text) + "` isn't a surface://<server>/<name> uri");
}

Result<SurfaceUri> SurfaceUri::make(std::string_view server, std::string_view name) {
    return parse(std::format("{}://{}/{}", SCHEME, server, name));
}

std::string_view SurfaceUri::server() const noexcept {
    const std::string_view rest = std::string_view(text_).substr(SCHEME.size() + 3);
    return rest.substr(0, rest.find('/'));
}

std::string_view SurfaceUri::name() const noexcept {
    const std::string_view rest = std::string_view(text_).substr(SCHEME.size() + 3);
    return rest.substr(rest.find('/') + 1);
}

Result<std::shared_ptr<const Frame>> FrameReceiver::recv(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, timeout, [&] { return !queue_.empty() || closed_; });
    if (queue_.empty()) {
        if (closed_) return fail(Errc::closed, "the surface is closed");
        return std::shared_ptr<const Frame>{};
    }
    auto frame = std::move(queue_.front());
    queue_.pop_front();
    return frame;
}

std::shared_ptr<const Frame> FrameReceiver::try_recv() {
    std::lock_guard lock(mutex_);
    if (queue_.empty()) return nullptr;
    auto frame = std::move(queue_.front());
    queue_.pop_front();
    return frame;
}

std::uint64_t FrameReceiver::take_lagged() {
    std::lock_guard lock(mutex_);
    return std::exchange(lagged_, 0);
}

void FrameReceiver::push(std::shared_ptr<const Frame> frame) {
    {
        std::lock_guard lock(mutex_);
        if (queue_.size() == capacity_) {
            queue_.pop_front();
            ++lagged_;
        }
        queue_.push_back(std::move(frame));
    }
    cv_.notify_all();
}

void FrameReceiver::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    cv_.notify_all();
}

FrameSender::~FrameSender() {
    for (auto& weak : receivers_)
        if (auto receiver = weak.lock()) receiver->close();
}

std::shared_ptr<FrameReceiver> FrameSender::subscribe() {
    auto receiver = std::make_shared<FrameReceiver>(capacity_);
    std::lock_guard lock(mutex_);
    receivers_.push_back(receiver);
    return receiver;
}

std::size_t FrameSender::send(std::shared_ptr<const Frame> frame) {
    std::lock_guard lock(mutex_);
    std::erase_if(receivers_, [](const auto& weak) { return weak.expired(); });
    for (auto& weak : receivers_)
        if (auto receiver = weak.lock()) receiver->push(frame);
    return receivers_.size();
}

std::size_t FrameSender::receiver_count() {
    std::lock_guard lock(mutex_);
    return static_cast<std::size_t>(std::ranges::count_if(receivers_, [](const auto& weak) { return !weak.expired(); }));
}

} // namespace loa::contracts::surface
