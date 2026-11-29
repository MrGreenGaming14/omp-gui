#include "loa/sandbox/proto.hpp"

#include <format>

#include "loa/runtime/text_utf8.hpp"
#include "loa/sandbox/channel.hpp"

namespace loa::sandbox::proto {

namespace {

#define LOA_TRY(var, expr)                                                                                                                 \
    auto var = (expr);                                                                                                                     \
    if (!var) return std::unexpected(std::move(var).error())

constexpr std::uint64_t U64_MAX = ~std::uint64_t{0};

// postcard: integers above u8 are LEB128 varints (signed ones zigzag first), enum variants a
// varint index, options a 0/1 tag, sequences a varint length.
struct Writer {
    Bytes out;
    void varint(std::uint64_t v) {
        for (; v >= 0x80; v >>= 7) out.push_back(static_cast<char>(v | 0x80));
        out.push_back(static_cast<char>(v));
    }
    void i32(std::int32_t v) { varint((static_cast<std::uint32_t>(v) << 1) ^ static_cast<std::uint32_t>(v >> 31)); }
    void boolean(bool v) { out.push_back(v ? 1 : 0); }
    void bytes(std::string_view b) {
        varint(b.size());
        out.append(b);
    }
    template <typename T, typename F>
    void option(const std::optional<T>& v, F put) {
        boolean(v.has_value());
        if (v) put(*v);
    }
};

loa::Error invalid(std::string_view what) { return loa::Error(ErrorCode::parse, std::format("sandbox protocol: {}", what)); }

constexpr std::string_view END = "Hit the end of buffer, expected more data";

struct Reader {
    std::string_view in;

    Result<std::uint64_t> varint(int max_bytes = 10, std::uint64_t max = U64_MAX) {
        std::uint64_t v = 0;
        for (int i = 0; i < max_bytes; ++i) {
            if (in.empty()) return std::unexpected(invalid(END));
            const auto byte = static_cast<std::uint8_t>(in.front());
            in.remove_prefix(1);
            v |= static_cast<std::uint64_t>(byte & 0x7f) << (7 * i);
            if (!(byte & 0x80)) {
                if (v > max) break;
                return v;
            }
        }
        return std::unexpected(invalid("Found a bad varint"));
    }
    Result<std::uint32_t> u32() {
        LOA_TRY(v, varint(5, 0xffffffffu));
        return static_cast<std::uint32_t>(*v);
    }
    Result<std::int32_t> i32() {
        LOA_TRY(v, u32());
        return static_cast<std::int32_t>(*v >> 1) ^ -static_cast<std::int32_t>(*v & 1);
    }
    Result<bool> boolean() {
        if (in.empty()) return std::unexpected(invalid(END));
        const auto byte = static_cast<std::uint8_t>(in.front());
        in.remove_prefix(1);
        if (byte > 1) return std::unexpected(invalid("Found a bool that wasn't 0 or 1"));
        return byte == 1;
    }
    Result<std::string> bytes() {
        LOA_TRY(len, varint());
        if (*len > in.size()) return std::unexpected(invalid(END));
        std::string out(in.substr(0, *len));
        in.remove_prefix(*len);
        return out;
    }
    Result<std::string> string() {
        auto s = bytes();
        if (s && !runtime::text::valid_utf8(*s)) return std::unexpected(invalid("Found invalid UTF-8"));
        return s;
    }
    template <typename T, typename F>
    Result<> option(std::optional<T>& to, F get) {
        auto tag = boolean();
        if (!tag) return std::unexpected(invalid("Found an Option discriminant that wasn't 0 or 1"));
        if (!*tag) return {};
        LOA_TRY(v, get());
        to = std::move(*v);
        return {};
    }
};

Result<ExecRequest> read_exec(Reader& r) {
    ExecRequest exec;
    LOA_TRY(argc, r.varint());
    for (std::uint64_t i = 0; i < *argc; ++i) {
        LOA_TRY(arg, r.string());
        exec.argv.push_back(std::move(*arg));
    }
    LOA_TRY(cwd, r.option(exec.cwd, [&] { return r.string(); }));
    LOA_TRY(envc, r.varint());
    for (std::uint64_t i = 0; i < *envc; ++i) {
        LOA_TRY(key, r.string());
        LOA_TRY(value, r.string());
        exec.env.emplace_back(std::move(*key), std::move(*value));
    }
    LOA_TRY(in, r.option(exec.stdin_data, [&] { return r.bytes(); }));
    LOA_TRY(timeout, r.option(exec.timeout_ms, [&] { return r.varint(); }));
    return exec;
}

Bytes framed(const Bytes& body) {
    const auto len = static_cast<std::uint32_t>(body.size());
    Bytes out;
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((len >> (8 * i)) & 0xff));
    return out + body;
}

std::string debug_bytes(std::string_view data) {
    std::string out = "[";
    for (std::size_t i = 0; i < data.size(); ++i) out += (i ? ", " : "") + std::to_string(static_cast<std::uint8_t>(data[i]));
    return out + "]";
}

std::string debug_opt(const std::optional<std::int32_t>& v) { return v ? std::format("Some({})", *v) : std::string("None"); }

std::string debug_str(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

// Rust `read_exact`: the bytes read before the stream ended.
Result<std::size_t> read_exact(ByteReader& reader, char* buf, std::size_t len) {
    std::size_t got = 0;
    while (got < len) {
        LOA_TRY(n, reader.read({buf + got, len - got}));
        if (*n == 0) break;
        got += *n;
    }
    return got;
}

} // namespace

ExecRequest ExecRequest::shell(std::string_view script, const std::vector<std::string>& args) {
    ExecRequest exec{{"/bin/sh", "-c", std::string(script), "sh"}};
    exec.argv.insert(exec.argv.end(), args.begin(), args.end());
    return exec;
}

std::optional<std::uint32_t> response_id(const Response& response) noexcept {
    return std::visit([](const auto& r) -> std::optional<std::uint32_t> {
        if constexpr (requires { r.id; }) return r.id;
        else return std::nullopt;
    }, response);
}

std::string debug(const Response& response) {
    return std::visit(
        [](const auto& r) -> std::string {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, response::Ready>) return std::format("Ready {{ version: {} }}", r.version);
            else if constexpr (std::is_same_v<T, response::Stdout>) return std::format("Stdout {{ id: {}, data: {} }}", r.id, debug_bytes(r.data));
            else if constexpr (std::is_same_v<T, response::Stderr>) return std::format("Stderr {{ id: {}, data: {} }}", r.id, debug_bytes(r.data));
            else if constexpr (std::is_same_v<T, response::Exit>)
                return std::format("Exit {{ id: {}, status: ExitStatus {{ code: {}, signal: {}, timed_out: {} }} }}", r.id,
                                   debug_opt(r.status.code), debug_opt(r.status.signal), r.status.timed_out);
            else return std::format("Error {{ id: {}, message: {} }}", r.id, debug_str(r.message));
        },
        response);
}

Bytes encode(const Request& request) {
    Writer w;
    w.varint(request.index());
    if (const auto* exec = std::get_if<request::Exec>(&request)) {
        const auto& e = exec->exec;
        const auto bytes = [&](const std::string& s) { w.bytes(s); };
        w.varint(exec->id);
        w.varint(e.argv.size());
        for (const auto& arg : e.argv) w.bytes(arg);
        w.option(e.cwd, bytes);
        w.varint(e.env.size());
        for (const auto& [key, value] : e.env) {
            w.bytes(key);
            w.bytes(value);
        }
        w.option(e.stdin_data, bytes);
        w.option(e.timeout_ms, [&](std::uint64_t v) { w.varint(v); });
    }
    return std::move(w.out);
}

Bytes encode(const Response& response) {
    Writer w;
    w.varint(response.index());
    std::visit(
        [&](const auto& r) {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, response::Ready>) w.varint(r.version);
            else w.varint(r.id);
            if constexpr (requires { r.data; }) w.bytes(r.data);
            if constexpr (requires { r.message; }) w.bytes(r.message);
            if constexpr (std::is_same_v<T, response::Exit>) {
                const auto i32 = [&](std::int32_t v) { w.i32(v); };
                w.option(r.status.code, i32);
                w.option(r.status.signal, i32);
                w.boolean(r.status.timed_out);
            }
        },
        response);
    return std::move(w.out);
}

Bytes frame(const Request& request) { return framed(encode(request)); }
Bytes frame(const Response& response) { return framed(encode(response)); }

std::expected<Request, loa::Error> decode_request(std::string_view body) {
    Reader r{body};
    LOA_TRY(variant, r.u32());
    if (*variant == 1) return request::Shutdown{};
    if (*variant != 0) return std::unexpected(invalid("Found an enum discriminant that was out of range"));
    LOA_TRY(id, r.u32());
    LOA_TRY(exec, read_exec(r));
    return request::Exec{*id, std::move(*exec)};
}

std::expected<Response, loa::Error> decode_response(std::string_view body) {
    Reader r{body};
    LOA_TRY(variant, r.u32());
    if (*variant > 4) return std::unexpected(invalid("Found an enum discriminant that was out of range"));
    LOA_TRY(first, r.u32());
    if (*variant == 0) return response::Ready{*first};
    if (*variant == 3) {
        ExitStatus status;
        LOA_TRY(code, r.option(status.code, [&] { return r.i32(); }));
        LOA_TRY(signal, r.option(status.signal, [&] { return r.i32(); }));
        LOA_TRY(timed_out, r.boolean());
        status.timed_out = *timed_out;
        return response::Exit{*first, status};
    }
    if (*variant == 4) {
        LOA_TRY(message, r.string());
        return response::Error{*first, std::move(*message)};
    }
    LOA_TRY(data, r.bytes());
    if (*variant == 1) return response::Stdout{*first, std::move(*data)};
    return response::Stderr{*first, std::move(*data)};
}

std::expected<bool, loa::Error> read_frame(ByteReader& reader, Bytes& buf) {
    char header[4];
    LOA_TRY(got, read_exact(reader, header, 4));
    if (*got < 4) return false;
    std::uint32_t len = 0;
    for (int i = 0; i < 4; ++i) len |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(header[i])) << (8 * i);
    if (len > MAX_FRAME) return std::unexpected(loa::Error(ErrorCode::parse, std::format("frame of {} bytes is over the limit", len)));
    buf.resize(len);
    LOA_TRY(body, read_exact(reader, buf.data(), len));
    if (*body < len) return std::unexpected(loa::Error(ErrorCode::io, "failed to fill whole buffer"));
    return true;
}

std::expected<bool, loa::Error> skip_to_magic(ByteReader& reader) {
    char byte = 0;
    for (std::size_t matched = 0; matched < MAGIC.size();) {
        LOA_TRY(n, reader.read({&byte, 1}));
        if (*n == 0) return false;
        // MAGIC starts with a NUL found nowhere else in it, so a mismatch restarts at this byte.
        matched = MAGIC[matched] == byte ? matched + 1 : byte == MAGIC[0] ? 1 : 0;
    }
    return true;
}

std::expected<void, loa::Error> write_hello(ByteWriter& writer) {
    return writer.write_all(Bytes(MAGIC) + frame(Response{response::Ready{VERSION}}));
}

} // namespace loa::sandbox::proto
