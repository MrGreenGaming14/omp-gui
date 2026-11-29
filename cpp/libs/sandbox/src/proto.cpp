#include "proto.hpp"

#include <format>

#include "loa/runtime/proc.hpp"

namespace loa::sandbox {

ExecRequest ExecRequest::shell(std::string_view script, const std::vector<std::string>& args) {
    ExecRequest exec{{"/bin/sh", "-c", std::string(script), "sh"}};
    exec.argv.insert(exec.argv.end(), args.begin(), args.end());
    return exec;
}

} // namespace loa::sandbox

namespace loa::sandbox::wire {

namespace {

struct Writer {
    std::string out;
    template <typename T> void num(T v) {
        for (std::size_t i = 0; i < sizeof(T); ++i) out.push_back(static_cast<char>((static_cast<std::uint64_t>(v) >> (8 * i)) & 0xff));
    }
    void str(std::string_view s) {
        num(static_cast<std::uint32_t>(s.size()));
        out.append(s);
    }
    template <typename T, typename F> void opt(const std::optional<T>& v, F put) {
        out.push_back(v ? 1 : 0);
        if (v) put(*v);
    }
};

struct Reader {
    std::string_view in;
    bool ok = true;
    bool take(std::size_t n) {
        ok = ok && in.size() >= n;
        return ok;
    }
    template <typename T> T num() {
        std::uint64_t v = 0;
        if (!take(sizeof(T))) return 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) v |= std::uint64_t{static_cast<std::uint8_t>(in[i])} << (8 * i);
        in.remove_prefix(sizeof(T));
        return static_cast<T>(v);
    }
    std::string str() {
        const auto n = num<std::uint32_t>();
        if (!take(n)) return {};
        std::string s(in.substr(0, n));
        in.remove_prefix(n);
        return s;
    }
    template <typename T, typename F> std::optional<T> opt(F get) {
        if (num<std::uint8_t>() == 0) return std::nullopt;
        return get();
    }
};

} // namespace

std::string frame(const Msg& m) {
    Writer w;
    w.num(static_cast<std::uint8_t>(m.tag));
    w.num(m.id);
    const auto& e = m.exec;
    switch (m.tag) {
    case Tag::exec:
        w.num(static_cast<std::uint32_t>(e.argv.size()));
        for (const auto& a : e.argv) w.str(a);
        w.opt(e.cwd, [&](const std::string& s) { w.str(s); });
        w.num(static_cast<std::uint32_t>(e.env.size()));
        for (const auto& [k, v] : e.env) w.str(k), w.str(v);
        w.opt(e.stdin_data, [&](const std::string& s) { w.str(s); });
        w.opt(e.timeout_ms, [&](std::uint64_t v) { w.num(v); });
        break;
    case Tag::exit:
        w.opt(m.status.code, [&](std::int32_t v) { w.num(v); });
        w.opt(m.status.signal, [&](std::int32_t v) { w.num(v); });
        w.num(static_cast<std::uint8_t>(m.status.timed_out));
        break;
    case Tag::out:
    case Tag::err:
    case Tag::error: w.str(m.data); break;
    default: break;
    }
    Writer framed;
    framed.num(static_cast<std::uint32_t>(w.out.size()));
    return framed.out + w.out;
}

Result<Msg> decode(std::string_view body) {
    Reader r{body};
    Msg m;
    const auto tag = r.num<std::uint8_t>();
    if (tag > static_cast<std::uint8_t>(Tag::error)) return fail(Errc::protocol, std::format("sandbox protocol: unknown tag {}", tag));
    m.tag = static_cast<Tag>(tag);
    m.id = r.num<std::uint32_t>();
    auto& e = m.exec;
    const auto str = [&] { return r.str(); };
    if (m.tag == Tag::exec) {
        for (auto n = r.num<std::uint32_t>(); r.ok && n > 0; --n) e.argv.push_back(r.str());
        e.cwd = r.opt<std::string>(str);
        for (auto n = r.num<std::uint32_t>(); r.ok && n > 0; --n) {
            auto key = r.str();
            e.env.emplace_back(std::move(key), r.str());
        }
        e.stdin_data = r.opt<std::string>(str);
        e.timeout_ms = r.opt<std::uint64_t>([&] { return r.num<std::uint64_t>(); });
    } else if (m.tag == Tag::exit) {
        m.status.code = r.opt<std::int32_t>([&] { return r.num<std::int32_t>(); });
        m.status.signal = r.opt<std::int32_t>([&] { return r.num<std::int32_t>(); });
        m.status.timed_out = r.num<std::uint8_t>() != 0;
    } else if (m.tag == Tag::out || m.tag == Tag::err || m.tag == Tag::error) {
        m.data = r.str();
    }
    if (!r.ok || !r.in.empty()) return fail(Errc::protocol, "sandbox protocol: malformed frame");
    return m;
}

namespace {
// The bytes read before the stream ended.
Result<std::size_t> read_exact(const Channel& in, char* buf, std::size_t len) {
    std::size_t got = 0;
    while (got < len) {
        auto n = in.read({buf + got, len - got});
        if (!n) return std::unexpected(n.error());
        if (*n == 0) break;
        got += *n;
    }
    return got;
}
} // namespace

Result<bool> read_frame(const Channel& in, std::string& buf) {
    char header[4];
    auto got = read_exact(in, header, 4);
    if (!got) return std::unexpected(got.error());
    if (*got < 4) return false;
    const auto len = Reader{std::string_view(header, 4)}.num<std::uint32_t>();
    if (len > MAX_FRAME) return fail(Errc::protocol, std::format("sandbox protocol: frame of {} bytes is over the limit", len));
    buf.resize(len);
    auto body = read_exact(in, buf.data(), len);
    if (!body) return std::unexpected(body.error());
    if (*body < len) return fail(Errc::io, "sandbox protocol: stream ended inside a frame");
    return true;
}

Result<bool> skip_to_magic(const Channel& in) {
    char byte = 0;
    for (std::size_t matched = 0; matched < MAGIC.size();) {
        auto n = in.read({&byte, 1});
        if (!n) return std::unexpected(n.error());
        if (*n == 0) return false;
        // MAGIC starts with a NUL found nowhere else in it, so a mismatch restarts at this byte.
        matched = MAGIC[matched] == byte ? matched + 1 : byte == MAGIC[0] ? 1 : 0;
    }
    return true;
}

std::string hello() { return std::string(MAGIC) + frame(Msg{.tag = Tag::ready, .id = VERSION}); }

Channel process_channel(std::shared_ptr<runtime::Process> p) {
    return Channel{
        [p](std::span<char> buf) { return p->read_out(buf); },
        [p](std::string_view bytes) -> Result<> {
            if (auto n = p->write(bytes); !n) return std::unexpected(n.error());
            return {};
        },
        [p] { p->close_in(); },
    };
}

std::string lossy(std::string_view s, bool trim) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<std::uint8_t>(s[i]);
        const std::size_t n = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 4;
        bool ok = n < 4 && i + n < s.size();
        std::uint32_t cp = n == 0 ? c : n == 1 ? c & 0x1f : n == 2 ? c & 0x0f : c & 0x07;
        for (std::size_t k = 1; ok && k <= n; ++k) {
            const auto cc = static_cast<std::uint8_t>(s[i + k]);
            ok = (cc & 0xc0) == 0x80;
            cp = (cp << 6) | (cc & 0x3f);
        }
        ok = ok && !((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || cp > 0x10ffff ||
                     (cp >= 0xd800 && cp <= 0xdfff));
        out.append(ok ? s.substr(i, n + 1) : "\xEF\xBF\xBD");
        i += ok ? n + 1 : 1;
    }
    if (!trim) return out;
    const auto ws = " \t\n\r\f\v";
    const auto start = out.find_first_not_of(ws);
    if (start == std::string::npos) return {};
    return out.substr(start, out.find_last_not_of(ws) - start + 1);
}

} // namespace loa::sandbox::wire
