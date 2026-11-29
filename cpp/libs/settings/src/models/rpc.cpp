#include "loa/settings/models/rpc.hpp"

#include <concepts>

namespace loa::settings::models::rpc {

namespace json = runtime::json;

namespace {

// A decode failure; `prefixed` once the struct name is in front.
struct Fail {
    std::string message;
    bool prefixed = false;
};

[[noreturn]] void fail(std::string_view key, std::string_view what) {
    throw Fail{"field `" + std::string(key) + "` " + std::string(what)};
}

enum : int { Req = 1 };

// The tag and id every login UI frame starts with.
struct Head {
    std::string method, id;
};

template <class T>
constexpr std::string_view kStruct{};
template <class T>
constexpr bool is_optional = false;
template <class T>
constexpr bool is_optional<std::optional<T>> = true;

// `each(s, f)` calls `f(jsonKey, member, flags)` per field in serde's order.
#define LOA_FIELDS(T)                                                                                                  \
    template <>                                                                                                        \
    constexpr std::string_view kStruct<T> = #T;                                                                        \
    template <class S, class F>                                                                                        \
        requires std::same_as<std::remove_const_t<S>, T>                                                               \
    void each(S& s, F&& f)

LOA_FIELDS(Head) {
    f("method", s.method, Req);
    f("id", s.id, Req);
}
LOA_FIELDS(LoginProvider) {
    f("id", s.id, Req);
    f("name", s.name, Req);
    f("available", s.available, Req);
    f("authenticated", s.authenticated, Req);
}
LOA_FIELDS(ModelCost) {
    f("input", s.input, Req);
    f("output", s.output, Req);
    f("cacheRead", s.cache_read, Req);
    f("cacheWrite", s.cache_write, Req);
}
LOA_FIELDS(ThinkingConfig) {
    f("mode", s.mode, Req);
    f("efforts", s.efforts);
    f("defaultLevel", s.default_level);
}
LOA_FIELDS(ModelInfo) {
    f("id", s.id, Req);
    f("name", s.name, Req);
    f("provider", s.provider, Req);
    f("api", s.api);
    f("reasoning", s.reasoning);
    f("input", s.input);
    f("cost", s.cost);
    f("contextWindow", s.context_window);
    f("maxTokens", s.max_tokens);
    f("thinking", s.thinking);
}
LOA_FIELDS(OpenUrl) {
    f("id", s.id, Req);
    f("url", s.url, Req);
    f("launchUrl", s.launch_url);
    f("instructions", s.instructions);
}
LOA_FIELDS(Notify) {
    f("id", s.id, Req);
    f("message", s.message, Req);
    f("notifyType", s.notify_type);
}
LOA_FIELDS(Input) {
    f("id", s.id, Req);
    f("title", s.title, Req);
    f("placeholder", s.placeholder);
    f("timeout", s.timeout);
}
LOA_FIELDS(Cancel) {
    f("id", s.id, Req);
    f("targetId", s.target_id, Req);
}
LOA_FIELDS(UiValue) {
    f("id", s.id, Req);
    f("value", s.value, Req);
}
LOA_FIELDS(UiCancelled) {
    f("id", s.id, Req);
    f("cancelled", s.cancelled, Req);
}
LOA_FIELDS(LogoutAccount) {
    f("credentialId", s.credential_id, Req);
    f("provider", s.provider, Req);
    f("label", s.label, Req);
    f("detail", s.detail, Req);
    f("type", s.kind, Req);
    f("active", s.active, Req);
}
#undef LOA_FIELDS

// `LoginUiRequest` tags by variant index.
constexpr std::string_view kMethods[] = {"open_url", "notify", "input", "cancel"};

struct Codec {
    static void get(const json::Value& m, std::string_view key, std::string& out) {
        auto* s = m.as_string();
        if (!s) fail(key, "is not a string");
        out = *s;
    }
    static void get(const json::Value& m, std::string_view key, bool& out) {
        auto* b = m.as_bool();
        if (!b) fail(key, "is not a boolean");
        out = *b;
    }
    static void get(const json::Value& m, std::string_view key, double& out) {
        auto d = m.as_f64();
        if (!d) fail(key, "is not a number");
        out = *d;
    }
    static void get(const json::Value& m, std::string_view key, std::int64_t& out) {
        auto n = m.as_i64();
        if (!n) fail(key, "is not an integer");
        out = *n;
    }
    static void get(const json::Value& m, std::string_view key, std::uint64_t& out) {
        auto n = m.as_u64();
        if (!n) fail(key, "is not an unsigned integer");
        out = *n;
    }
    // `#[serde(default)] Vec<String>`: null is rejected, as serde does.
    static void get(const json::Value& m, std::string_view key, std::vector<std::string>& out) {
        auto* a = m.as_array();
        if (!a) fail(key, "is not an array");
        for (const auto& item : *a) {
            auto* s = item.as_string();
            if (!s) fail(key, "holds a non-string");
            out.push_back(*s);
        }
    }
    // `#[serde(default)] Option<T>`: null is none.
    template <class T>
    static void get(const json::Value& m, std::string_view key, std::optional<T>& out) {
        if (!m.is_null()) get(m, key, out.emplace());
    }
    template <class T>
        requires(!kStruct<T>.empty())
    static void get(const json::Value& m, std::string_view, T& out) {
        decode(m, out, kStruct<T>);
    }

    template <class T>
    static void decode(const json::Value& v, T& out, std::string_view what) {
        try {
            const json::Object* obj = v.as_object();
            if (!obj) throw Fail{"expected an object"};
            each(out, [&](std::string_view key, auto& member, int flags = 0) {
                if (const json::Value* m = v.find(key)) get(*m, key, member);
                else if (flags & Req) throw Fail{"missing field `" + std::string(key) + "`"};
            });
            if constexpr (std::same_as<T, ModelInfo>) {
                for (const auto& [key, value] : *obj) {
                    bool known = false;
                    each(out, [&](std::string_view k, auto&, int = 0) { known = known || k == key; });
                    if (!known) out.extra.emplace_back(key, value);
                }
            }
        } catch (Fail& f) {
            if (!f.prefixed) f.message = std::string(what) + ": " + f.message, f.prefixed = true;
            throw;
        }
    }

    template <class T>
    static std::expected<T, loa::Error> from(const json::Value& v, std::string_view what) {
        try {
            T out;
            decode(v, out, what);
            return out;
        } catch (Fail& f) {
            return std::unexpected(loa::Error(ErrorCode::parse, std::move(f.message)));
        }
    }

    static json::Value put(const std::string& s) { return s; }
    static json::Value put(bool b) { return b; }
    static json::Value put(double d) { return d; }
    static json::Value put(std::int64_t n) { return n; }
    static json::Value put(std::uint64_t n) { return n; }
    static json::Value put(const std::vector<std::string>& list) { return json::Array(list.begin(), list.end()); }
    template <class T>
    static json::Value put(const std::optional<T>& o) {
        return o ? put(*o) : json::Value(nullptr);
    }
    template <class T>
        requires(!kStruct<T>.empty())
    static json::Value put(const T& s, json::Object o = {}) {
        each(s, [&](std::string_view key, const auto& member, int = 0) { o.emplace_back(std::string(key), put(member)); });
        if constexpr (std::same_as<T, ModelInfo>) o.insert(o.end(), s.extra.begin(), s.extra.end());
        return o;
    }
};

} // namespace

const std::string& response_id(const UiResponse& response) noexcept {
    return std::visit([](const auto& r) -> const std::string& { return r.id; }, response);
}

std::expected<LoginProvider, loa::Error> login_provider_from_json(const json::Value& v) {
    return Codec::from<LoginProvider>(v, "LoginProvider");
}
std::expected<ModelCost, loa::Error> model_cost_from_json(const json::Value& v) {
    return Codec::from<ModelCost>(v, "ModelCost");
}
std::expected<ThinkingConfig, loa::Error> thinking_config_from_json(const json::Value& v) {
    return Codec::from<ThinkingConfig>(v, "ThinkingConfig");
}
std::expected<ModelInfo, loa::Error> model_info_from_json(const json::Value& v) {
    return Codec::from<ModelInfo>(v, "ModelInfo");
}
std::expected<LogoutAccount, loa::Error> logout_account_from_json(const json::Value& v) {
    return Codec::from<LogoutAccount>(v, "LogoutAccount");
}

json::Value to_json(const LoginProvider& v) { return Codec::put(v); }
json::Value to_json(const ModelCost& v) { return Codec::put(v); }
json::Value to_json(const ThinkingConfig& v) { return Codec::put(v); }
json::Value to_json(const ModelInfo& v) { return Codec::put(v); }
json::Value to_json(const LogoutAccount& v) { return Codec::put(v); }
json::Value to_json(const UiResponse& v) {
    return std::visit([](const auto& r) { return Codec::put(r); }, v);
}

std::expected<LoginUiRequest, loa::Error> login_ui_request_from_json(const json::Value& v) {
    constexpr std::string_view what = "LoginUiRequest";
    auto head = Codec::from<Head>(v, what);
    if (!head) return std::unexpected(std::move(head.error()));
    if (head->method == kMethods[0]) return Codec::from<OpenUrl>(v, what);
    if (head->method == kMethods[1]) return Codec::from<Notify>(v, what);
    if (head->method == kMethods[2]) return Codec::from<Input>(v, what);
    if (head->method == kMethods[3]) return Codec::from<Cancel>(v, what);
    return std::unexpected(loa::Error(ErrorCode::parse, "LoginUiRequest: unknown variant `" + head->method + "`"));
}

json::Value to_json(const LoginUiRequest& v) {
    return std::visit(
        [&](const auto& r) { return Codec::put(r, {{"method", std::string(kMethods[v.index()])}}); }, v);
}

std::expected<UiResponse, loa::Error> ui_response_from_json(const json::Value& v) {
    if (v.as_object()) {
        if (auto r = Codec::from<UiValue>(v, "UiResponse")) return *r;
        if (auto r = Codec::from<UiCancelled>(v, "UiResponse")) return *r;
        return std::unexpected(
            loa::Error(ErrorCode::parse, "UiResponse: data did not match any variant of untagged enum UiResponse"));
    }
    return std::unexpected(loa::Error(ErrorCode::parse, "UiResponse: expected an object"));
}

} // namespace loa::settings::models::rpc
