// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/crypto.hpp"

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/pem.h>

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <climits>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace cupid {
namespace {
constexpr std::size_t MAX_PRIVATE_PEM_BYTES = 65'536;
constexpr char KEY_NAME[] = "ML-DSA-65";

using Pkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using PkeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using Digest = std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)>;
using DigestContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
using Signature = std::unique_ptr<EVP_SIGNATURE, decltype(&EVP_SIGNATURE_free)>;

struct BioDeleter {
    void operator()(BIO* bio) const noexcept { BIO_free(bio); }
};
using Bio = std::unique_ptr<BIO, BioDeleter>;

struct PrivateBioDeleter {
    void operator()(BIO* bio) const noexcept {
        char* data = nullptr;
        const auto size = BIO_get_mem_data(bio, &data);
        if (size > 0 && data != nullptr) {
            OPENSSL_cleanse(data, static_cast<std::size_t>(size));
        }
        BIO_free(bio);
    }
};
using PrivateBio = std::unique_ptr<BIO, PrivateBioDeleter>;

struct PrivateBytes {
    Bytes data;
    PrivateBytes() : data(MAX_PRIVATE_PEM_BYTES + 1) {}
    ~PrivateBytes() { OPENSSL_cleanse(data.data(), data.size()); }
    PrivateBytes(const PrivateBytes&) = delete;
    PrivateBytes& operator=(const PrivateBytes&) = delete;
};

[[noreturn]] void crypto_error(const char* message) {
    ERR_clear_error();
    throw Error(message);
}

EVP_PKEY* native_key(const std::shared_ptr<void>& key) {
    return static_cast<EVP_PKEY*>(key.get());
}

PkeyContext key_context(EVP_PKEY* key) {
    PkeyContext context(EVP_PKEY_CTX_new_from_pkey(nullptr, key, nullptr), EVP_PKEY_CTX_free);
    if (!context) crypto_error("Cannot create ML-DSA-65 key context");
    return context;
}

Bytes export_public(EVP_PKEY* key) {
    Bytes bytes(PUBLIC_KEY_BYTES);
    std::size_t size = 0;
    if (EVP_PKEY_is_a(key, KEY_NAME) != 1 ||
        EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY,
                                       bytes.data(), bytes.size(), &size) != 1 ||
        size != PUBLIC_KEY_BYTES) {
        crypto_error("Key is not a valid ML-DSA-65 public key");
    }
    return bytes;
}

Pkey import_public(std::span<const Byte> bytes) {
    if (bytes.size() != PUBLIC_KEY_BYTES) throw Error("Invalid ML-DSA-65 public key length");
    PkeyContext context(EVP_PKEY_CTX_new_from_name(nullptr, KEY_NAME, nullptr), EVP_PKEY_CTX_free);
    if (!context || EVP_PKEY_fromdata_init(context.get()) != 1) {
        crypto_error("ML-DSA-65 is unavailable; OpenSSL 3.5 or newer is required");
    }
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY,
                                         const_cast<Byte*>(bytes.data()), bytes.size()),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY* raw = nullptr;
    const auto result = EVP_PKEY_fromdata(context.get(), &raw, EVP_PKEY_PUBLIC_KEY, parameters);
    Pkey key(raw, EVP_PKEY_free);
    if (result != 1 || !key) crypto_error("Invalid ML-DSA-65 public key");
    auto checker = key_context(key.get());
    if (EVP_PKEY_public_check(checker.get()) != 1) crypto_error("Invalid ML-DSA-65 public key");
    return key;
}

void validate_private(EVP_PKEY* key) {
    (void)export_public(key);
    auto checker = key_context(key);
    if (EVP_PKEY_private_check(checker.get()) != 1 ||
        EVP_PKEY_pairwise_check(checker.get()) != 1) {
        crypto_error("Private key does not contain a valid ML-DSA-65 key pair");
    }
}

int no_password(char*, int, int, void*) { return 0; }

#ifdef _WIN32
class Handle {
public:
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
    ~Handle() { if (value_ != INVALID_HANDLE_VALUE && value_ != nullptr) CloseHandle(value_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE get() const { return value_; }
    bool valid() const { return value_ != INVALID_HANDLE_VALUE && value_ != nullptr; }
private:
    HANDLE value_;
};

struct LocalDeleter {
    void operator()(void* pointer) const noexcept { if (pointer) LocalFree(pointer); }
};

Bytes process_user() {
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
        throw Error("Cannot determine the wallet file owner");
    }
    Handle token(raw_token);
    DWORD size = 0;
    (void)GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (size == 0) throw Error("Cannot determine the wallet file owner");
    Bytes data(size);
    if (!GetTokenInformation(token.get(), TokenUser, data.data(), size, &size)) {
        throw Error("Cannot determine the wallet file owner");
    }
    return data;
}

void check_private_file(HANDLE file, PSID user) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        throw Error("Wallet must be a regular file");
    }
    PSECURITY_DESCRIPTOR raw_descriptor = nullptr;
    PACL acl = nullptr;
    PSID owner = nullptr;
    const auto status = GetSecurityInfo(file, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner, nullptr, &acl, nullptr, &raw_descriptor);
    std::unique_ptr<void, LocalDeleter> descriptor(raw_descriptor);
    if (status != ERROR_SUCCESS || !owner || !EqualSid(owner, user) || !acl || acl->AceCount != 1) {
        throw Error("Wallet permissions must allow only the current user");
    }
    void* raw_ace = nullptr;
    if (!GetAce(acl, 0, &raw_ace)) throw Error("Cannot inspect wallet permissions");
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw_ace);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
        (ace->Header.AceFlags & INHERIT_ONLY_ACE) != 0 ||
        !EqualSid(const_cast<DWORD*>(&ace->SidStart), user)) {
        throw Error("Wallet permissions must allow only the current user");
    }
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    if (!GetSecurityDescriptorControl(descriptor.get(), &control, &revision) ||
        (control & SE_DACL_PROTECTED) == 0) {
        throw Error("Wallet permissions must block inherited access");
    }
}

std::size_t read_private_file(const std::filesystem::path& path, PrivateBytes& bytes) {
    auto user_data = process_user();
    const auto user = reinterpret_cast<TOKEN_USER*>(user_data.data())->User.Sid;
    Handle file(CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.valid()) throw Error("Cannot open wallet file");
    check_private_file(file.get(), user);
    DWORD count = 0;
    if (!ReadFile(file.get(), bytes.data.data(), static_cast<DWORD>(bytes.data.size()), &count, nullptr)) {
        throw Error("Cannot read wallet file");
    }
    if (count == 0 || count > MAX_PRIVATE_PEM_BYTES) throw Error("Invalid wallet file size");
    return count;
}

void write_private_file(const std::filesystem::path& path, std::span<const Byte> bytes) {
    auto user_data = process_user();
    const auto user = reinterpret_cast<TOKEN_USER*>(user_data.data())->User.Sid;
    EXPLICIT_ACCESSW access{};
    access.grfAccessPermissions = FILE_ALL_ACCESS;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = static_cast<LPWSTR>(user);
    PACL raw_acl = nullptr;
    if (SetEntriesInAclW(1, &access, nullptr, &raw_acl) != ERROR_SUCCESS) {
        throw Error("Cannot create owner-only wallet permissions");
    }
    std::unique_ptr<void, LocalDeleter> acl(raw_acl);
    SECURITY_DESCRIPTOR descriptor{};
    if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorOwner(&descriptor, user, FALSE) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, raw_acl, FALSE) ||
        !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
        throw Error("Cannot create owner-only wallet permissions");
    }
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};
    Handle file(CreateFileW(path.c_str(), GENERIC_WRITE | READ_CONTROL, 0, &attributes,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.valid()) throw Error("Cannot create wallet file; existing files are never overwritten");
    check_private_file(file.get(), user);
    DWORD count = 0;
    if (!WriteFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) ||
        count != bytes.size() || !FlushFileBuffers(file.get())) {
        throw Error("Cannot finish writing wallet file; inspect the incomplete file before retrying");
    }
}
#else
class FileDescriptor {
public:
    explicit FileDescriptor(int value) : value_(value) {}
    ~FileDescriptor() { if (value_ >= 0) ::close(value_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    int get() const { return value_; }
private:
    int value_;
};

void check_private_file(int file) {
    struct stat status{};
    if (::fstat(file, &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid != ::geteuid() ||
        (status.st_mode & 0077) != 0 || status.st_nlink != 1) {
        throw Error("Wallet must be an owner-only regular file; use a filesystem with private permissions");
    }
}

std::size_t read_private_file(const std::filesystem::path& path, PrivateBytes& bytes) {
    FileDescriptor file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) throw Error("Cannot open wallet file");
    check_private_file(file.get());
    std::size_t size = 0;
    while (size < bytes.data.size()) {
        const auto count = ::read(file.get(), bytes.data.data() + size, bytes.data.size() - size);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw Error("Cannot read wallet file");
        if (count == 0) break;
        size += static_cast<std::size_t>(count);
    }
    if (size == 0 || size > MAX_PRIVATE_PEM_BYTES) throw Error("Invalid wallet file size");
    return size;
}

void write_private_file(const std::filesystem::path& path, std::span<const Byte> bytes) {
    FileDescriptor file(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.get() < 0) throw Error("Cannot create wallet file; existing files are never overwritten");
    if (::fchmod(file.get(), 0600) != 0) throw Error("Cannot restrict wallet permissions");
    check_private_file(file.get());
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = ::write(file.get(), bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw Error("Cannot finish writing wallet file; inspect the incomplete file before retrying");
        offset += static_cast<std::size_t>(count);
    }
    if (::fsync(file.get()) != 0) {
        throw Error("Cannot flush wallet file; inspect the incomplete file before retrying");
    }
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    FileDescriptor directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory.get() < 0 || ::fsync(directory.get()) != 0) {
        throw Error("Wallet was written, but its directory could not be flushed; preserve the file before retrying");
    }
}
#endif
} // namespace

void require_crypto() {
    if (OpenSSL_version_num() < 0x30500000L) {
        throw Error("CupidCoin requires OpenSSL 3.5 or newer with native ML-DSA-65 support");
    }
    Digest digest(EVP_MD_fetch(nullptr, "SHA3-384", nullptr), EVP_MD_free);
    Signature signature(EVP_SIGNATURE_fetch(nullptr, KEY_NAME, nullptr), EVP_SIGNATURE_free);
    PkeyContext key(EVP_PKEY_CTX_new_from_name(nullptr, KEY_NAME, nullptr), EVP_PKEY_CTX_free);
    if (!digest || EVP_MD_get_size(digest.get()) != static_cast<int>(Hash{}.size()) || !signature || !key) {
        crypto_error("Required SHA3-384 or ML-DSA-65 provider is unavailable");
    }
}

std::string crypto_version() { return OpenSSL_version(OPENSSL_VERSION); }

Hash tagged_hash(std::string_view tag, std::span<const Byte> data) {
    if (tag.size() > std::numeric_limits<std::uint32_t>::max()) throw Error("Hash tag is too long");
    Digest digest(EVP_MD_fetch(nullptr, "SHA3-384", nullptr), EVP_MD_free);
    DigestContext context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const auto length = static_cast<std::uint32_t>(tag.size());
    const std::array<Byte, 4> encoded_length{
        static_cast<Byte>(length), static_cast<Byte>(length >> 8),
        static_cast<Byte>(length >> 16), static_cast<Byte>(length >> 24)
    };
    Hash output{};
    unsigned int output_size = 0;
    if (!digest || !context || EVP_DigestInit_ex2(context.get(), digest.get(), nullptr) != 1 ||
        EVP_DigestUpdate(context.get(), encoded_length.data(), encoded_length.size()) != 1 ||
        (!tag.empty() && EVP_DigestUpdate(context.get(), tag.data(), tag.size()) != 1) ||
        (!data.empty() && EVP_DigestUpdate(context.get(), data.data(), data.size()) != 1) ||
        EVP_DigestFinal_ex(context.get(), output.data(), &output_size) != 1 || output_size != output.size()) {
        crypto_error("Cannot compute SHA3-384 hash");
    }
    return output;
}

Hash key_commitment(std::span<const Byte> public_key) {
    (void)import_public(public_key);
    Bytes encoded;
    encoded.reserve(2 + public_key.size());
    encoded.push_back(static_cast<Byte>(ML_DSA_65));
    encoded.push_back(static_cast<Byte>(ML_DSA_65 >> 8));
    encoded.insert(encoded.end(), public_key.begin(), public_key.end());
    return tagged_hash("CupidCoin/key/v1", encoded);
}

KeyPair::KeyPair(std::shared_ptr<void> key) : key_(std::move(key)) {
    if (!key_) throw Error("Missing ML-DSA-65 private key");
}

KeyPair KeyPair::generate() {
    require_crypto();
    PkeyContext context(EVP_PKEY_CTX_new_from_name(nullptr, KEY_NAME, nullptr), EVP_PKEY_CTX_free);
    if (!context || EVP_PKEY_keygen_init(context.get()) != 1) crypto_error("Cannot initialize ML-DSA-65 key generation");
    EVP_PKEY* raw = nullptr;
    const auto result = EVP_PKEY_generate(context.get(), &raw);
    Pkey key(raw, EVP_PKEY_free);
    if (result != 1 || !key) crypto_error("Cannot generate ML-DSA-65 key pair");
    validate_private(key.get());
    return KeyPair(std::shared_ptr<void>(key.release(), [](void* value) { EVP_PKEY_free(static_cast<EVP_PKEY*>(value)); }));
}

KeyPair KeyPair::load(const std::filesystem::path& file) {
    require_crypto();
    PrivateBytes bytes;
    const auto size = read_private_file(file, bytes);
    constexpr std::string_view header = "-----BEGIN PRIVATE KEY-----";
    if (size <= header.size() ||
        !std::equal(header.begin(), header.end(), bytes.data.begin()) ||
        (bytes.data[header.size()] != '\n' && bytes.data[header.size()] != '\r')) {
        throw Error("Wallet must contain one unencrypted PKCS8 private key");
    }
    Bio input(BIO_new_mem_buf(bytes.data.data(), static_cast<int>(size)));
    if (!input) crypto_error("Cannot read private key encoding");
    Pkey key(PEM_read_bio_PrivateKey_ex(input.get(), nullptr, no_password, nullptr, nullptr, nullptr), EVP_PKEY_free);
    if (!key) crypto_error("Malformed or unsupported private key encoding");
    char* tail = nullptr;
    const auto remaining = BIO_get_mem_data(input.get(), &tail);
    if (remaining < 0 || (remaining > 0 &&
        !std::all_of(tail, tail + remaining,
                     [](unsigned char value) { return std::isspace(value) != 0; }))) {
        crypto_error("Unexpected data after private key");
    }
    validate_private(key.get());
    return KeyPair(std::shared_ptr<void>(key.release(), [](void* value) { EVP_PKEY_free(static_cast<EVP_PKEY*>(value)); }));
}

void KeyPair::save(const std::filesystem::path& file) const {
    PrivateBio output(BIO_new(BIO_s_mem()));
    if (!output || PEM_write_bio_PKCS8PrivateKey(output.get(), native_key(key_), nullptr,
                                                nullptr, 0, nullptr, nullptr) != 1) {
        crypto_error("Cannot encode ML-DSA-65 private key");
    }
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output.get(), &data);
    if (size <= 0 || static_cast<std::size_t>(size) > MAX_PRIVATE_PEM_BYTES) {
        crypto_error("Unexpected private key encoding size");
    }
    write_private_file(file, std::span<const Byte>(reinterpret_cast<const Byte*>(data), static_cast<std::size_t>(size)));
}

Bytes KeyPair::public_key() const { return export_public(native_key(key_)); }

Bytes KeyPair::sign(std::span<const Byte> message) const {
    auto context = key_context(native_key(key_));
    Signature algorithm(EVP_SIGNATURE_fetch(nullptr, KEY_NAME, nullptr), EVP_SIGNATURE_free);
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<char*>(SIGNING_CONTEXT.data()), SIGNING_CONTEXT.size()),
        OSSL_PARAM_construct_end()
    };
    if (!algorithm || EVP_PKEY_sign_message_init(context.get(), algorithm.get(), parameters) != 1) {
        crypto_error("Cannot initialize ML-DSA-65 signing");
    }
    Bytes signature(SIGNATURE_BYTES);
    std::size_t size = signature.size();
    static constexpr Byte empty_message = 0;
    const auto* data = message.empty() ? &empty_message : message.data();
    if (EVP_PKEY_sign(context.get(), signature.data(), &size, data, message.size()) != 1 || size != SIGNATURE_BYTES) {
        crypto_error("ML-DSA-65 signing failed");
    }
    return signature;
}

Hash KeyPair::owner() const { return key_commitment(public_key()); }

bool verify_signature(std::span<const Byte> public_key, std::span<const Byte> signature,
                      std::span<const Byte> message) {
    if (public_key.size() != PUBLIC_KEY_BYTES || signature.size() != SIGNATURE_BYTES) return false;
    auto key = import_public(public_key);
    auto context = key_context(key.get());
    Signature algorithm(EVP_SIGNATURE_fetch(nullptr, KEY_NAME, nullptr), EVP_SIGNATURE_free);
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<char*>(SIGNING_CONTEXT.data()), SIGNING_CONTEXT.size()),
        OSSL_PARAM_construct_end()
    };
    if (!algorithm || EVP_PKEY_verify_message_init(context.get(), algorithm.get(), parameters) != 1) {
        crypto_error("Cannot initialize ML-DSA-65 verification");
    }
    static constexpr Byte empty_message = 0;
    const auto* data = message.empty() ? &empty_message : message.data();
    const auto result = EVP_PKEY_verify(context.get(), signature.data(), signature.size(), data, message.size());
    ERR_clear_error();
    return result == 1;
}
} // namespace cupid
