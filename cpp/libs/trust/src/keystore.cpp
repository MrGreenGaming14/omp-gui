#include "loa/trust/keystore.hpp"

#include <openssl/crypto.h>

#include <string_view>
#include <system_error>

#include "loa/runtime/fs.hpp"

#if defined(_WIN32)
#include <windows.h>
#include <aclapi.h>

#include <openssl/rand.h>

#include <vector>
#endif

namespace loa::trust {
namespace {

std::unexpected<TrustError> file_error(const std::filesystem::path& path, const std::string& e) {
    return std::unexpected(TrustError(TrustError::Kind::store, path.string() + ": " + e));
}

#if defined(_WIN32)
std::string last_error(DWORD code = GetLastError()) { return std::system_category().message(static_cast<int>(code)); }

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Handle() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};

std::expected<Handle, std::string> create(const std::filesystem::path& path) {
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h)) return std::unexpected(last_error());
    DWORD needed = 0;
    GetTokenInformation(token.h, TokenUser, nullptr, 0, &needed);
    if (needed == 0) return std::unexpected(last_error());
    std::vector<std::uintptr_t> buffer((needed + sizeof(std::uintptr_t) - 1) / sizeof(std::uintptr_t));
    if (!GetTokenInformation(token.h, TokenUser, buffer.data(), needed, &needed)) return std::unexpected(last_error());
    PSID sid = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    EXPLICIT_ACCESS_W access{};
    access.grfAccessPermissions = FILE_ALL_ACCESS;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = 0;
    access.Trustee.pMultipleTrustee = nullptr;
    access.Trustee.MultipleTrusteeOperation = NO_MULTIPLE_TRUSTEE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = static_cast<LPWSTR>(sid);
    PACL acl = nullptr;
    if (const DWORD r = SetEntriesInAclW(1, &access, nullptr, &acl); r != ERROR_SUCCESS) return std::unexpected(last_error(r));
    struct AclGuard {
        PACL p;
        ~AclGuard() { LocalFree(p); }
    } guard{acl};
    SECURITY_DESCRIPTOR descriptor{};
    if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
        !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
        return std::unexpected(last_error());
    SECURITY_ATTRIBUTES attrs{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};
    Handle file;
    file.h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_DELETE, &attrs, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file.h == INVALID_HANDLE_VALUE) return std::unexpected(last_error());
    DWORD flags = 0;
    const BOOL queried = GetVolumeInformationByHandleW(file.h, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0);
    if (!queried || !(flags & FILE_PERSISTENT_ACLS)) {
        std::string error = queried ? "the key folder's volume can't restrict file access" : last_error();
        CloseHandle(std::exchange(file.h, INVALID_HANDLE_VALUE));
        DeleteFileW(path.c_str());
        return std::unexpected(error);
    }
    return file;
}

// Writes `secret` to a fresh owner-only file next to `path`, then renames it over `path`.
std::expected<void, std::string> store_private(const std::filesystem::path& path, std::span<const std::uint8_t> secret) {
    std::filesystem::path dir = path.parent_path();
    if (dir.empty()) dir = ".";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return std::unexpected(ec.message());
    for (int attempt = 0;; ++attempt) {
        unsigned char nonce[6];
        if (RAND_bytes(nonce, sizeof nonce) != 1) return std::unexpected(std::string("os random source failed"));
        static constexpr char digits[] = "abcdefghijklmnopqrstuvwxyz0123456789";
        std::string name = ".node-key-";
        for (const auto b : nonce) name += digits[b % 36];
        const auto temp = dir / name;
        auto file = create(temp);
        if (!file) {
            if (GetLastError() == ERROR_FILE_EXISTS && attempt < 16) continue;
            return std::unexpected(file.error());
        }
        DWORD written = 0;
        const bool ok = WriteFile(file->h, secret.data(), static_cast<DWORD>(secret.size()), &written, nullptr) &&
                        written == secret.size() && FlushFileBuffers(file->h);
        const std::string write_error = ok ? std::string() : last_error();
        CloseHandle(std::exchange(file->h, INVALID_HANDLE_VALUE));
        if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const std::string error = ok ? last_error() : write_error;
            DeleteFileW(temp.c_str());
            return std::unexpected(error);
        }
        return {};
    }
}
#endif

} // namespace

void SecretBytes::wipe() noexcept {
    if (!bytes_.empty()) OPENSSL_cleanse(bytes_.data(), bytes_.size());
    bytes_.clear();
}

Result<std::optional<SecretBytes>> FileKeyStore::load() const {
    auto read = runtime::fs::read_optional(path_);
    if (!read) return file_error(path_, read.error().to_string());
    if (!*read) return std::optional<SecretBytes>();
    std::string& text = **read;
    SecretBytes secret(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    if (!text.empty()) OPENSSL_cleanse(text.data(), text.size());
    return std::optional<SecretBytes>(std::move(secret));
}

Result<void> FileKeyStore::store(std::span<const std::uint8_t> secret) const {
#if defined(_WIN32)
    if (auto r = store_private(path_, secret); !r) return file_error(path_, r.error());
#else
    const std::string_view bytes(reinterpret_cast<const char*>(secret.data()), secret.size());
    if (auto r = runtime::fs::write_atomic(path_, bytes, 0600u); !r) return file_error(path_, r.error().to_string());
#endif
    return {};
}

Result<void> FileKeyStore::remove() const {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return file_error(path_, ec.message());
    return {};
}

KeySource FallbackStore::source() const {
    std::lock_guard lock(mutex_);
    if (!fell_back_) return key_source::Keychain{};
    return key_source::File{fallback_->path().value_or(std::filesystem::path()), *fell_back_};
}

Result<std::optional<SecretBytes>> FallbackStore::load() const {
    auto primary = primary_->load();
    if (primary && !*primary) {
        // Migrate a key left in the fallback into the primary store.
        auto secret = fallback_->load();
        if (!secret || !*secret) return secret;
        auto seed = seed_of((*secret)->bytes());
        if (!seed) return std::unexpected(seed.error());
        auto stored = primary_->store(*seed);
        OPENSSL_cleanse(seed->data(), seed->size());
        if (!stored) return std::unexpected(stored.error());
        if (auto r = fallback_->remove(); !r) return std::unexpected(r.error());
        return secret;
    }
    if (!primary && primary.error().kind() == TrustError::Kind::unavailable) {
        {
            std::lock_guard lock(mutex_);
            fell_back_ = primary.error().message();
        }
        return fallback_->load();
    }
    return primary;
}

Result<std::pair<NodeIdentity, KeySource>> load_app_identity(const std::filesystem::path& data_dir) {
    const FallbackStore store(std::make_shared<OsKeychain>(), std::make_shared<FileKeyStore>(FileKeyStore::in_dir(data_dir)));
    auto identity = NodeIdentity::load_or_create(store);
    if (!identity) return std::unexpected(identity.error());
    return std::pair{std::move(*identity), store.source()};
}

} // namespace loa::trust
