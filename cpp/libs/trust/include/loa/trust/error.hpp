#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>

namespace loa::trust {

// Length of the secret seed, which is all that is stored.
inline constexpr std::size_t SECRET_KEY_LENGTH = 32;

// `message` is the variant's payload: a text, grant id, path, action, node id or lifetime.
struct TrustError {
    enum class Kind {
        store,             // the key store failed
        unavailable,       // the OS credential store can't be used at all; a FallbackStore moves on
        wrong_length,      // the store holds a value that is not a 32 byte seed (`found` bytes)
        random,            // the OS random source failed
        key,               // an invalid key
        sql,               // the grant database failed
        json,              // a grant definition doesn't encode or decode
        biscuit,           // the Biscuit library refused
        action,            // `detail` grants don't support action `message`
        no_scopes,         // a grant needs at least one scope
        no_actions,        // a scope needs at least one action
        ttl,               // token lifetime `message` is not positive
        node_id,           // node id `message` doesn't fit a grant
        folder_path,       // folder path `message` isn't normalized and absolute
        unknown_grant,     // grant `message` is unknown
        revoked,           // grant `message` is revoked
        expired,           // grant `message` has ended
        not_holder,        // the requester doesn't hold grant `message`
        reshare_forbidden, // grant `message` may not be re-shared
        parent_expired,    // the re-shared-from grant `message` has no current token
        malformed,         // a malformed grant token
    };

    TrustError(Kind kind, std::string message = {}, std::string detail = {})
        : kind_(kind), message_(std::move(message)), detail_(std::move(detail)) {}
    [[nodiscard]] static TrustError wrong_length(std::size_t found) {
        TrustError e(Kind::wrong_length, std::to_string(found));
        e.found_ = found;
        return e;
    }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] std::size_t found() const noexcept { return found_; }
    // Rust `Display`, e.g. `os keychain unavailable: …`.
    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const TrustError&, const TrustError&) = default;

  private:
    Kind kind_;
    std::string message_;
    std::string detail_;
    std::size_t found_ = 0;
};

template <class T>
using Result = std::expected<T, TrustError>;

} // namespace loa::trust
