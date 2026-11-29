#pragma once

// Private: the transport an `Engine` speaks to its harness through (see transport.cpp).

#include <atomic>
#include <future>
#include <unordered_map>

#include "loa/harness/harness.hpp"
#include "loa/runtime/proc.hpp"

namespace loa::harness {

class Transport {
  public:
    using Inbound = std::function<void(std::optional<Json> frame, const Error* closed)>;

    Transport(contracts::Launch launch, Framing framing, Inbound inbound)
        : launch_(std::move(launch)), framing_(std::move(framing)), inbound_(std::move(inbound)) {}
    ~Transport() { stop(ms(0)); }

    Result<> start();
    Result<Json> request(std::string_view method, Json params, ms timeout);
    Result<> write(const Json& frame);
    std::string next_id();
    Result<Json> http(std::string_view method, std::string_view path, const Json* body);
    void listen(std::string path);
    void stop(ms grace);

  private:
    void read_out();
    void read_err();
    void line(std::string_view text);
    void closed(Error error);

    contracts::Launch launch_;
    Framing framing_;
    Inbound inbound_;
    std::optional<runtime::Process> proc_;
    std::mutex write_mutex_, pending_mutex_, err_mutex_, proc_mutex_;
    std::unordered_map<std::string, std::promise<Result<Json>>> pending_;
    std::optional<Error> closed_;
    std::string err_tail_;
    std::uint64_t next_id_ = 1;
    std::atomic<bool> stopping_{false};
    std::jthread out_thread_, err_thread_, sse_thread_;
};

} // namespace loa::harness
