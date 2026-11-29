#pragma once

#include <asio/awaitable.hpp>

#include <cstdint>
#include <format>
#include <string>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include "loa/surfaces/vnc/decode.hpp"
#include "loa/surfaces/vnc/proto.hpp"
#include "loa/surfaces/vnc/vnc.hpp"

namespace loa::surfaces::vnc::detail {

struct Failure {
    RfbError error;
};

[[noreturn]] inline void fail(RfbError error) { throw Failure{std::move(error)}; }

inline std::string rect_debug(Rect r) {
    return std::format("Rect {{ x: {}, y: {}, width: {}, height: {} }}", r.x, r.y, r.width, r.height);
}

std::u32string utf8_decode(std::string_view s);
std::string utf8_encode(char32_t c);

using WriteFn = std::function<asio::awaitable<void>(std::span<const std::uint8_t> bytes)>;

asio::awaitable<ServerInit> handshake(Reader& rd, const WriteFn& write, const std::string& endpoint,
                                      PasswordSource& passwords, bool shared);

} // namespace loa::surfaces::vnc::detail
