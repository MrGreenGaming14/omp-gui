#pragma once

// Grant scopes, the requests they answer, and verified Biscuit grant tokens.

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/core/value.hpp"
#include "loa/trust/key.hpp"

namespace loa::core {
class Dom;
}

namespace loa::trust {

enum class Action : std::uint8_t {
    view,    // read the session or watch the surface
    suggest, // send prompts or edits the owner applies after review
    drive,   // prompt the session, answer its decisions, use its tools; or send input to a surface
    fork,    // copy the session and run it on the peer's own machine and keys
    read,
    write,
    exec,
};

[[nodiscard]] std::string_view as_str(Action action) noexcept;
[[nodiscard]] std::optional<Action> parse_action(std::string_view text) noexcept;
// Actions granted along with this one.
[[nodiscard]] std::span<const Action> implied(Action action) noexcept;

using ActionSet = std::set<Action>;

// The resources of the issuing node.
namespace resource {
struct Session { std::string id; friend bool operator==(const Session&, const Session&) = default; }; // one session, by its `<session id>`
struct Prompt { std::string session; core::NodeId turn; friend bool operator==(const Prompt&, const Prompt&) = default; }; // one `<turn>` subtree of a session
struct Project { std::string id; friend bool operator==(const Project&, const Project&) = default; }; // every session whose `<session project>` is this project
struct FutureSessions { std::int64_t after_ms = 0; friend bool operator==(const FutureSessions&, const FutureSessions&) = default; }; // every session the node creates at or after `after_ms`
struct Ssh { std::string host; friend bool operator==(const Ssh&, const Ssh&) = default; }; // one SSH host as named in the Remote hosts list
struct Surface { std::string uri; friend bool operator==(const Surface&, const Surface&) = default; }; // one surface, by `surface://server/name` uri
struct Sandbox { friend bool operator==(const Sandbox&, const Sandbox&) = default; }; // running sandbox tasks on the issuing node
struct Folder { std::string path; friend bool operator==(const Folder&, const Folder&) = default; }; // one folder and everything under it, by normalized absolute path
} // namespace resource

using Resource = std::variant<resource::Session, resource::Prompt, resource::Project, resource::FutureSessions,
                              resource::Ssh, resource::Surface, resource::Sandbox, resource::Folder>;

// Whether `resource`'s kind takes `action` at all.
[[nodiscard]] bool takes(const Resource& resource, Action action) noexcept;

// A resource and the actions granted on it, implied actions included.
struct Scope {
    Resource resource;
    ActionSet actions;

    // Checks the actions fit the resource and adds the implied ones it takes.
    [[nodiscard]] static Result<Scope> make(Resource resource, std::span<const Action> actions);
    [[nodiscard]] static Result<Scope> make(Resource resource, std::initializer_list<Action> actions) {
        return make(std::move(resource), std::span<const Action>(actions.begin(), actions.size()));
    }
    // Checks actions, prompt ids (fit an i64) and folder paths (absolute, normalized).
    [[nodiscard]] Result<> validate() const;

    friend bool operator==(const Scope&, const Scope&) = default;
};

// The folder and every folder above it, root first; none when `path` isn't absolute or has `..`.
[[nodiscard]] std::optional<std::vector<std::string>> folder_ancestors(std::string_view path);

struct SessionFacts {
    std::string id;
    std::int64_t created_ms = 0;
    std::optional<std::string> project;

    // Reads the facts from the `<session>` root; none for an empty DOM.
    [[nodiscard]] static std::optional<SessionFacts> from_dom(const core::Dom& dom);
    friend bool operator==(const SessionFacts&, const SessionFacts&) = default;
};

// The `<turn>` that `node` is in (or is), if any.
[[nodiscard]] std::optional<core::NodeId> turn_of(const core::Dom& dom, core::NodeId node);

// What a request acts on. Views borrow from the caller.
namespace target {
struct Session { const SessionFacts* session = nullptr; std::optional<core::NodeId> turn; }; // `turn`: the turn the requested element is in, none for the whole session
struct Ssh { std::string_view host; };
struct Surface { std::string_view uri; };
struct Sandbox {};
struct Folder { std::string_view path; }; // grants on it or above it cover it
} // namespace target

using Target = std::variant<target::Session, target::Ssh, target::Surface, target::Sandbox, target::Folder>;

// One thing a peer wants to do.
struct Request {
    Action action;
    Target target;

    [[nodiscard]] static Request session(Action a, const SessionFacts& s) { return {a, target::Session{&s, std::nullopt}}; }
    [[nodiscard]] static Request turn(Action a, const SessionFacts& s, core::NodeId t) { return {a, target::Session{&s, t}}; }
    [[nodiscard]] static Request ssh(Action a, std::string_view host) { return {a, target::Ssh{host}}; }
    [[nodiscard]] static Request surface(Action a, std::string_view uri) { return {a, target::Surface{uri}}; }
    [[nodiscard]] static Request sandbox(Action a) { return {a, target::Sandbox{}}; }
    [[nodiscard]] static Request folder(Action a, std::string_view path) { return {a, target::Folder{path}}; }
};

// Name of the app's MCP server for SSH tools.
inline constexpr std::string_view REMOTE_SERVER = "remote";
// Default lifetime of a token. Grants renew well before this runs out.
inline constexpr std::int64_t DEFAULT_TTL_MS = 10 * 60'000;

// Id of one grant definition; stays the same across renewals.
struct GrantId {
    std::string value;

    // 16 random bytes as lowercase hex.
    [[nodiscard]] static GrantId random();
    [[nodiscard]] const std::string& as_str() const noexcept { return value; }
    friend bool operator==(const GrantId&, const GrantId&) = default;
    friend auto operator<=>(const GrantId&, const GrantId&) = default;
};

// One holder in a token's chain: the original grant (index 0) or a re-share.
struct Link {
    GrantId grant;
    PublicKey holder;
    // The root for index 0, the previous holder for a re-share.
    PublicKey issuer;
    std::int64_t expires_ms = 0;
    bool reshare = false; // whether `holder` may re-share
    friend bool operator==(const Link&, const Link&) = default;
};

struct Chain; // a parsed token; private to the library

// A token whose holder proved possession (from `Store::verify`). Answers requests until it expires.
class VerifiedGrant {
  public:
    explicit VerifiedGrant(std::shared_ptr<const Chain> chain) : chain_(std::move(chain)) {}

    // The holders from the original grant to the presenter.
    [[nodiscard]] const std::vector<Link>& chain() const noexcept;
    // The earliest expiry in the chain.
    [[nodiscard]] std::int64_t expires_ms() const noexcept;
    // `permission_denied` naming why: expired, no such right, or narrowed away by a re-share.
    [[nodiscard]] Result<> authorize(const Request& request, std::int64_t now_ms) const;

  private:
    std::shared_ptr<const Chain> chain_;
};

// The rights `root` signed into a token.
[[nodiscard]] Result<std::vector<Scope>> token_scopes(std::span<const std::uint8_t> token, const PublicKey& root);

} // namespace loa::trust
