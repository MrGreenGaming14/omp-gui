#include "loa/contracts/account.hpp"
#include "loa/runtime/exec.hpp"

namespace loa::contracts {

Availability Availability::probe(const std::filesystem::path& program, const std::vector<std::string>& version_args) {
    namespace exec = loa::runtime::exec;
    auto exe = exec::which(program);
    if (!exe) return {AvailabilityStatus::NotInstalled, "`" + program.string() + "` not found", {}, {}};
    auto out = runtime::run({.program = *exe, .args = version_args}, {}, PROBE_TIMEOUT);
    if (!out || !out->status.ok()) {
        std::string why = out ? "exited " + out->status.to_string() : out.error().msg;
        return {AvailabilityStatus::Failed, std::move(why), std::move(*exe), {}};
    }
    auto version = exec::parse_version(out->out);
    return {AvailabilityStatus::Ready, version, std::move(*exe), version};
}

void LoginChannel::push(LoginControl c) {
    {
        std::scoped_lock lock(mutex_);
        if (std::holds_alternative<CancelLogin>(c)) cancelled_ = true;
        controls_.push_back(std::move(c));
    }
    cv_.notify_all();
}

std::optional<LoginControl> LoginChannel::next(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    if (!cv_.wait_for(lock, timeout, [&] { return !controls_.empty(); })) return std::nullopt;
    LoginControl c = std::move(controls_.front());
    controls_.pop_front();
    return c;
}

bool LoginChannel::cancelled() {
    std::scoped_lock lock(mutex_);
    return cancelled_;
}

} // namespace loa::contracts
