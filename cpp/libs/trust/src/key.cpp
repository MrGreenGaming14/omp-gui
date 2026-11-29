#include "loa/trust/key.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstdlib>
#include <system_error>

#include "chain.hpp"
#include "loa/bus/bus.hpp"
#include "loa/runtime/fs.hpp"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#elif defined(_WIN32)
#include <windows.h>
#include <aclapi.h>
#include <wincred.h>
#else
#include <libsecret/secret.h>
#endif

namespace loa::trust {
namespace {

constexpr const char* SERVICE = "loa";
constexpr const char* USER = "node-key";

Result<> fill_random(std::span<std::uint8_t> out) {
    if (RAND_bytes(out.data(), static_cast<int>(out.size())) == 1) return {};
    return fail(Errc::internal, "the OS random source failed");
}

std::unexpected<Error> not_a_key(std::string_view text) {
    return fail(Errc::invalid_argument, "not a public key: \"" + std::string(text) + '"');
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// RFC 4648 base32 (either case) without padding; trailing bits must be zero.
std::optional<std::vector<std::uint8_t>> base32_decode(std::string_view text) {
    std::vector<std::uint8_t> out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char raw : text) {
        const char c = raw >= 'a' && raw <= 'z' ? static_cast<char>(raw - 32) : raw;
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= '2' && c <= '7') v = c - '2' + 26;
        else return std::nullopt;
        acc = (acc << 5) | static_cast<std::uint32_t>(v);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>(acc >> bits));
            acc &= (1u << bits) - 1;
        }
    }
    if (acc != 0 || bits >= 5) return std::nullopt;
    return out;
}

// The small-order points (and their non-canonical encodings) strict verification refuses.
bool small_order(std::span<const std::uint8_t, 32> point) {
    static constexpr std::uint8_t blocked[4][32] = {
        {0},
        {1},
        {0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4, 0x89, 0xf2, 0xef, 0x98, 0xf0,
         0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6, 0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc, 0x05},
        {0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b, 0x76, 0x0d, 0x10, 0x67, 0x0f,
         0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39, 0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03, 0x7a},
    };
    const bool listed = std::ranges::any_of(blocked, [&](const auto& b) {
        return std::equal(point.begin(), point.begin() + 31, b) && (point[31] & 0x7f) == b[31];
    });
    // p-1, p and p+1 (y = -1, 0, 1 non-canonically): 0xec..0xee then 30 × 0xff then 0x7f.
    const bool high = point[0] >= 0xec && point[0] <= 0xee && (point[31] & 0x7f) == 0x7f &&
                      std::all_of(point.begin() + 1, point.begin() + 31, [](std::uint8_t b) { return b == 0xff; });
    return listed || high;
}

std::vector<std::uint8_t> proof_message(const Challenge& challenge, std::span<const std::uint8_t> token) {
    static constexpr std::string_view label{"loa-grant-proof/1\0", 18};
    std::vector<std::uint8_t> out(label.begin(), label.end());
    out.insert(out.end(), challenge.bytes.begin(), challenge.bytes.end());
    out.insert(out.end(), token.begin(), token.end());
    return out;
}

using Secret = std::optional<std::vector<std::uint8_t>>;

std::unexpected<Error> unavailable(std::string why) { return fail(Errc::unsupported, "os keychain unavailable: " + why); }

#if defined(__APPLE__)

struct Cf {
    CFTypeRef ref = nullptr;
    ~Cf() {
        if (ref) CFRelease(ref);
    }
};

std::unexpected<Error> keychain_error(OSStatus status) {
    std::string text = "OSStatus " + std::to_string(status);
    if (CFStringRef message = SecCopyErrorMessageString(status, nullptr)) {
        char buf[512];
        if (CFStringGetCString(message, buf, sizeof buf, kCFStringEncodingUTF8)) text = buf;
        CFRelease(message);
    }
    return unavailable(text);
}

CFMutableDictionaryRef query() {
    CFMutableDictionaryRef q = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef service = CFStringCreateWithCString(nullptr, SERVICE, kCFStringEncodingUTF8);
    CFStringRef account = CFStringCreateWithCString(nullptr, USER, kCFStringEncodingUTF8);
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(q, kSecAttrService, service);
    CFDictionarySetValue(q, kSecAttrAccount, account);
    CFRelease(service);
    CFRelease(account);
    return q;
}

constexpr OSStatus ITEM_NOT_FOUND = -25300;

Result<Secret> os_load() {
    Cf q{query()};
    auto* dict = (CFMutableDictionaryRef)q.ref;
    CFDictionarySetValue(dict, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(dict, kSecMatchLimit, kSecMatchLimitOne);
    Cf data;
    const OSStatus status = SecItemCopyMatching(dict, &data.ref);
    if (status == ITEM_NOT_FOUND) return Secret();
    if (status != errSecSuccess) return keychain_error(status);
    auto* bytes = (CFDataRef)data.ref;
    const auto* begin = CFDataGetBytePtr(bytes);
    return Secret(std::vector<std::uint8_t>(begin, begin + CFDataGetLength(bytes)));
}

Result<> os_store(std::span<const std::uint8_t> secret) {
    Cf q{query()};
    auto* dict = (CFMutableDictionaryRef)q.ref;
    Cf data{CFDataCreate(nullptr, secret.data(), static_cast<CFIndex>(secret.size()))};
    Cf update{CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
    CFDictionarySetValue((CFMutableDictionaryRef)update.ref, kSecValueData, data.ref);
    OSStatus status = SecItemUpdate(dict, (CFDictionaryRef)update.ref);
    if (status == ITEM_NOT_FOUND) {
        CFDictionarySetValue(dict, kSecValueData, data.ref);
        status = SecItemAdd(dict, nullptr);
    }
    if (status != errSecSuccess) return keychain_error(status);
    return {};
}

Result<> os_remove() {
    Cf q{query()};
    const OSStatus status = SecItemDelete((CFDictionaryRef)q.ref);
    if (status != errSecSuccess && status != ITEM_NOT_FOUND) return keychain_error(status);
    return {};
}

#elif defined(_WIN32)

constexpr const wchar_t* TARGET = L"node-key.loa";
constexpr const wchar_t* USER_W = L"node-key";

std::string last_error(DWORD code = GetLastError()) { return std::system_category().message(static_cast<int>(code)); }

Result<Secret> os_load() {
    PCREDENTIALW cred = nullptr;
    if (!CredReadW(TARGET, CRED_TYPE_GENERIC, 0, &cred)) {
        const DWORD code = GetLastError();
        if (code == ERROR_NOT_FOUND) return Secret();
        return unavailable(last_error(code));
    }
    std::vector<std::uint8_t> secret(cred->CredentialBlob, cred->CredentialBlob + cred->CredentialBlobSize);
    SecureZeroMemory(cred->CredentialBlob, cred->CredentialBlobSize);
    CredFree(cred);
    return Secret(std::move(secret));
}

Result<> os_store(std::span<const std::uint8_t> secret) {
    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = const_cast<LPWSTR>(TARGET);
    cred.UserName = const_cast<LPWSTR>(USER_W);
    cred.CredentialBlobSize = static_cast<DWORD>(secret.size());
    cred.CredentialBlob = const_cast<LPBYTE>(secret.data());
    cred.Persist = CRED_PERSIST_ENTERPRISE;
    if (!CredWriteW(&cred, 0)) return unavailable(last_error());
    return {};
}

Result<> os_remove() {
    if (!CredDeleteW(TARGET, CRED_TYPE_GENERIC, 0) && GetLastError() != ERROR_NOT_FOUND) return unavailable(last_error());
    return {};
}

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Handle() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};

// A new file only the current user can open, on a volume that keeps ACLs.
std::expected<Handle, std::string> create_private(const std::filesystem::path& path) {
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h)) return std::unexpected(last_error());
    DWORD needed = 0;
    GetTokenInformation(token.h, TokenUser, nullptr, 0, &needed);
    if (needed == 0) return std::unexpected(last_error());
    std::vector<std::uintptr_t> buffer((needed + sizeof(std::uintptr_t) - 1) / sizeof(std::uintptr_t));
    if (!GetTokenInformation(token.h, TokenUser, buffer.data(), needed, &needed)) return std::unexpected(last_error());
    EXPLICIT_ACCESS_W access{};
    access.grfAccessPermissions = FILE_ALL_ACCESS;
    access.grfAccessMode = SET_ACCESS;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = static_cast<LPWSTR>(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid);
    PACL acl = nullptr;
    if (const DWORD r = SetEntriesInAclW(1, &access, nullptr, &acl); r != ERROR_SUCCESS) return std::unexpected(last_error(r));
    std::unique_ptr<void, decltype(&LocalFree)> acl_guard(acl, &LocalFree);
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
std::expected<void, std::string> write_private(const std::filesystem::path& path, std::span<const std::uint8_t> secret) {
    std::filesystem::path dir = path.parent_path().empty() ? "." : path.parent_path();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return std::unexpected(ec.message());
    for (int attempt = 0;; ++attempt) {
        unsigned char nonce[6];
        if (RAND_bytes(nonce, sizeof nonce) != 1) return std::unexpected(std::string("os random source failed"));
        std::string name = ".node-key-";
        for (const auto b : nonce) name += "abcdefghijklmnopqrstuvwxyz0123456789"[b % 36];
        const auto temp = dir / name;
        auto file = create_private(temp);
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

#else

const SecretSchema* schema() {
    static const SecretSchema s = {
        "org.freedesktop.Secret.Generic",
        SECRET_SCHEMA_DONT_MATCH_NAME,
        {{"service", SECRET_SCHEMA_ATTRIBUTE_STRING}, {"username", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
        0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    return &s;
}

struct Attributes {
    GHashTable* table = g_hash_table_new(g_str_hash, g_str_equal);
    Attributes() {
        g_hash_table_insert(table, const_cast<char*>("service"), const_cast<char*>(SERVICE));
        g_hash_table_insert(table, const_cast<char*>("username"), const_cast<char*>(USER));
    }
    ~Attributes() { g_hash_table_unref(table); }
};

std::unexpected<Error> keychain_error(GError* error) {
    std::string text = error && error->message ? error->message : "secret service failure";
    if (error) g_error_free(error);
    return unavailable(std::move(text));
}

struct Items {
    GList* list = nullptr;
    ~Items() { g_list_free_full(list, g_object_unref); }
};

Result<GList*> find(Items& items, bool load) {
    GError* error = nullptr;
    int flags = SECRET_SEARCH_ALL | SECRET_SEARCH_UNLOCK;
    if (load) flags |= SECRET_SEARCH_LOAD_SECRETS;
    Attributes attrs;
    items.list = secret_password_searchv_sync(schema(), attrs.table, static_cast<SecretSearchFlags>(flags), nullptr, &error);
    if (error) return keychain_error(error);
    if (g_list_length(items.list) > 1) return fail(Errc::conflict, "the node key is matched by multiple credentials");
    return items.list;
}

Result<Secret> os_load() {
    Items items;
    auto found = find(items, true);
    if (!found) return std::unexpected(found.error());
    if (!*found) return Secret();
    GError* error = nullptr;
    SecretValue* value = secret_retrievable_retrieve_secret_sync(SECRET_RETRIEVABLE((*found)->data), nullptr, &error);
    if (error) return keychain_error(error);
    if (!value) return unavailable("the secret service returned no secret");
    gsize len = 0;
    const auto* data = reinterpret_cast<const std::uint8_t*>(secret_value_get(value, &len));
    Secret secret(std::vector<std::uint8_t>(data, data + len));
    secret_value_unref(value);
    return secret;
}

Result<> os_store(std::span<const std::uint8_t> secret) {
    Items items;
    if (auto found = find(items, false); !found) return std::unexpected(found.error());
    SecretValue* value = secret_value_new(reinterpret_cast<const gchar*>(secret.data()), static_cast<gssize>(secret.size()),
                                          "application/octet-stream");
    GError* error = nullptr;
    Attributes attrs;
    const std::string label = std::string("keyring:") + USER + "@" + SERVICE;
    secret_password_storev_binary_sync(schema(), attrs.table, SECRET_COLLECTION_DEFAULT, label.c_str(), value, nullptr, &error);
    secret_value_unref(value);
    if (error) return keychain_error(error);
    return {};
}

Result<> os_remove() {
    Items items;
    if (auto found = find(items, false); !found) return std::unexpected(found.error());
    GError* error = nullptr;
    Attributes attrs;
    secret_password_clearv_sync(schema(), attrs.table, nullptr, &error);
    if (error) return keychain_error(error);
    return {};
}

#endif

std::unexpected<Error> file_error(const std::filesystem::path& path, const Error& e) {
    return fail(e.code, path.string() + ": " + e.msg);
}

// The identity of a stored secret, which is wiped; a wrong length is `corrupt`.
Result<NodeIdentity> identity_of(std::vector<std::uint8_t>& secret) {
    const auto size = secret.size();
    std::array<std::uint8_t, SECRET_KEY_LENGTH> seed{};
    if (size == SECRET_KEY_LENGTH) std::ranges::copy(secret, seed.begin());
    if (!secret.empty()) OPENSSL_cleanse(secret.data(), secret.size());
    if (size != SECRET_KEY_LENGTH)
        return fail(Errc::corrupt, "the stored node key is " + std::to_string(size) + " bytes, not 32");
    auto identity = NodeIdentity::from_secret_bytes(seed);
    OPENSSL_cleanse(seed.data(), seed.size());
    return identity;
}

} // namespace

Result<PublicKey> PublicKey::from_hex(std::string_view text) {
    if (text.size() != 64) return not_a_key(text);
    PublicKey key;
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = hex_digit(text[2 * i]), lo = hex_digit(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return not_a_key(text);
        key.bytes[i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    return key;
}

Result<PublicKey> PublicKey::parse(std::string_view text) {
    PublicKey key;
    if (text.size() == 64) {
        auto hex = from_hex(text);
        if (!hex) return hex;
        key = *hex;
    } else {
        auto bytes = base32_decode(text);
        if (!bytes || bytes->size() != 32) return not_a_key(text);
        std::ranges::copy(*bytes, key.bytes.begin());
    }
    if (!is_point(key)) return fail(Errc::invalid_argument, "not an ed25519 point");
    return key;
}

bool PublicKey::verify(std::span<const std::uint8_t> message, std::span<const std::uint8_t, 64> signature) const {
    if (small_order(bytes) || small_order(signature.first<32>())) return false; // OpenSSL refuses non-points
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, bytes.data(), bytes.size()),
                                                            &EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    return key && ctx && EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
           EVP_DigestVerify(ctx.get(), signature.data(), signature.size(), message.data(), message.size()) == 1;
}

std::string PublicKey::to_string() const {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const auto b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

PublicKey from_bus(const bus::NodeKey& key) { return PublicKey{key.bytes}; }
bus::NodeKey to_bus(const PublicKey& key) { return bus::NodeKey{key.bytes}; }

Result<NodeIdentity> NodeIdentity::generate() {
    std::array<std::uint8_t, SECRET_KEY_LENGTH> seed{};
    if (auto r = fill_random(seed); !r) return std::unexpected(r.error());
    auto identity = from_secret_bytes(seed);
    OPENSSL_cleanse(seed.data(), seed.size());
    return identity;
}

NodeIdentity NodeIdentity::from_secret_bytes(std::span<const std::uint8_t, SECRET_KEY_LENGTH> seed) {
    NodeIdentity identity;
    std::ranges::copy(seed, identity.seed_.begin());
    // Every 32-byte string is a valid ed25519 seed.
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()),
                                                            &EVP_PKEY_free);
    std::size_t len = identity.public_.bytes.size();
    if (!key || EVP_PKEY_get_raw_public_key(key.get(), identity.public_.bytes.data(), &len) != 1 || len != identity.public_.bytes.size())
        std::abort();
    return identity;
}

NodeIdentity::~NodeIdentity() { OPENSSL_cleanse(seed_.data(), seed_.size()); }

Signature NodeIdentity::sign(std::span<const std::uint8_t> message) const {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed_.data(), seed_.size()),
                                                            &EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    Signature signature{};
    auto len = signature.size();
    if (!key || !ctx || EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
        EVP_DigestSign(ctx.get(), signature.data(), &len, message.data(), message.size()) != 1 || len != signature.size())
        std::abort();
    return signature;
}

Result<Secret> KeyStore::load() const {
    if (path_.empty()) return os_load();
    auto read = runtime::fs::read_optional(path_);
    if (!read) return file_error(path_, read.error());
    if (!*read) return Secret();
    std::string& text = **read;
    Secret secret(std::vector<std::uint8_t>(text.begin(), text.end()));
    if (!text.empty()) OPENSSL_cleanse(text.data(), text.size());
    return secret;
}

Result<> KeyStore::store(std::span<const std::uint8_t> secret) const {
    if (path_.empty()) return os_store(secret);
#if defined(_WIN32)
    if (auto r = write_private(path_, secret); !r) return fail(Errc::io, path_.string() + ": " + r.error());
#else
    const std::string_view bytes(reinterpret_cast<const char*>(secret.data()), secret.size());
    if (auto r = runtime::fs::write_atomic(path_, bytes, 0600u); !r) return file_error(path_, r.error());
#endif
    return {};
}

Result<> KeyStore::remove() const {
    if (path_.empty()) return os_remove();
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return fail(Errc::io, path_.string() + ": " + ec.message());
    return {};
}

Result<NodeIdentity> KeyStore::load_or_create() const {
    auto stored = load();
    if (!stored) return std::unexpected(stored.error());
    if (*stored) return identity_of(**stored);
    auto identity = NodeIdentity::generate();
    if (!identity) return identity;
    if (auto r = store(identity->secret_bytes()); !r) return std::unexpected(r.error());
    return identity;
}

Result<std::pair<NodeIdentity, KeySource>> load_identity(const KeyStore& primary, const KeyStore& fallback) {
    auto stored = primary.load();
    if (!stored && stored.error().code == Errc::unsupported) {
        auto identity = fallback.load_or_create();
        if (!identity) return std::unexpected(identity.error());
        return std::pair{std::move(*identity), KeySource{key_source::File{fallback.path(), stored.error().msg}}};
    }
    if (!stored) return std::unexpected(stored.error());
    const KeySource source = key_source::Keychain{};
    if (*stored) {
        auto identity = identity_of(**stored);
        if (!identity) return std::unexpected(identity.error());
        return std::pair{std::move(*identity), source};
    }
    auto left = fallback.load(); // migrate a key left in the fallback into the primary store
    if (!left) return std::unexpected(left.error());
    if (!*left) {
        auto identity = primary.load_or_create();
        if (!identity) return std::unexpected(identity.error());
        return std::pair{std::move(*identity), source};
    }
    auto identity = identity_of(**left);
    if (!identity) return std::unexpected(identity.error());
    if (auto moved = primary.store(identity->secret_bytes()); !moved) return std::unexpected(moved.error());
    if (auto r = fallback.remove(); !r) return std::unexpected(r.error());
    return std::pair{std::move(*identity), source};
}

Result<std::pair<NodeIdentity, KeySource>> load_app_identity(const std::filesystem::path& data_dir) {
    return load_identity(KeyStore::os_keychain(), KeyStore::file(data_dir / "node.key"));
}

Result<Challenge> Challenge::random() {
    Challenge challenge;
    if (auto r = fill_random(challenge.bytes); !r) return std::unexpected(r.error());
    return challenge;
}

Proof prove(const NodeIdentity& holder, const Challenge& challenge, std::span<const std::uint8_t> token) {
    return Proof{holder.sign(proof_message(challenge, token))};
}

bool proof_valid(const PublicKey& holder, const Challenge& challenge, std::span<const std::uint8_t> token,
                 const Proof& proof) {
    return holder.verify(proof_message(challenge, token), proof.bytes);
}

} // namespace loa::trust
