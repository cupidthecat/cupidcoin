// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/crypto.hpp"
#include "hd_wallet_envelope.hpp"

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/pem.h>
#include <openssl/rand.h>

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
#include "wallet_file.hpp"
#endif

namespace cupid {
namespace {
constexpr std::size_t MAX_PRIVATE_PEM_BYTES = 65'536;
constexpr char KEY_NAME[] = "ML-DSA-65";
// v1: magic/version (8), salt (16), nonce (12), ciphertext length (u32 LE),
// ciphertext (PKCS8 PEM), GCM tag (16). All 40 header bytes are authenticated.
// Fixed Argon2id parameters prevent untrusted headers from choosing resource costs.
constexpr std::array<Byte, 8> WALLET_MAGIC{'C','U','P','W','L','T',1,0};
constexpr std::array<Byte, 8> HD_WALLET_MAGIC{'C','U','P','H','D','W',1,0};
constexpr std::array<Byte, 8> PRIVATE_HD_WALLET_MAGIC{'C','U','P','H','D','I',1,0};
constexpr std::array<Byte, 8> TESTNET_V1_HD_WALLET_MAGIC{'C','U','P','H','D','T',1,0};

const std::array<Byte, 8>& hd_wallet_magic(std::uint32_t network) {
    switch (network) {
    case REGTEST_NETWORK: return HD_WALLET_MAGIC;
    case PRIVATE_TEST_NETWORK: return PRIVATE_HD_WALLET_MAGIC;
    case TESTNET_V1_NETWORK: return TESTNET_V1_HD_WALLET_MAGIC;
    default: throw Error("unsupported deterministic wallet network");
    }
}
constexpr std::size_t WALLET_SALT = 8;
constexpr std::size_t WALLET_NONCE = 24;
constexpr std::size_t WALLET_LENGTH = 36;
constexpr std::size_t WALLET_HEADER = 40;
constexpr std::size_t WALLET_TAG = 16;

using Pkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using PkeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using Digest = std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)>;
using DigestContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
using Signature = std::unique_ptr<EVP_SIGNATURE, decltype(&EVP_SIGNATURE_free)>;
using Kdf = std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)>;
using KdfContext = std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)>;
using Cipher = std::unique_ptr<EVP_CIPHER, decltype(&EVP_CIPHER_free)>;
using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

struct WalletKey {
    std::array<Byte, 32> bytes{};
    ~WalletKey() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
    WalletKey() = default;
    WalletKey(const WalletKey&) = delete;
    WalletKey& operator=(const WalletKey&) = delete;
};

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

Pkey decode_private(std::span<const Byte> bytes) {
    constexpr std::string_view header = "-----BEGIN PRIVATE KEY-----";
    if (bytes.size() <= header.size() ||
        !std::equal(header.begin(), header.end(), bytes.begin()) ||
        (bytes[header.size()] != '\n' && bytes[header.size()] != '\r')) {
        throw Error("Wallet must contain one unencrypted PKCS8 private key");
    }
    Bio input(BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size())));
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
    return key;
}

std::span<const Byte> encode_private(EVP_PKEY* key, BIO* output) {
    if (!output || PEM_write_bio_PKCS8PrivateKey(output, key, nullptr,
                                                nullptr, 0, nullptr, nullptr) != 1) {
        crypto_error("Cannot encode ML-DSA-65 private key");
    }
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output, &data);
    if (size <= 0 || static_cast<std::size_t>(size) > MAX_PRIVATE_PEM_BYTES) {
        crypto_error("Unexpected private key encoding size");
    }
    return {reinterpret_cast<const Byte*>(data), static_cast<std::size_t>(size)};
}

void derive_wallet_key(std::span<const Byte> passphrase, std::span<const Byte> salt, WalletKey& key) {
    if (passphrase.empty() || passphrase.size() > MAX_WALLET_PASSPHRASE_BYTES)
        throw Error("Wallet passphrase must contain 1 to 1024 bytes");
    // RFC 9106 section 7.4, second recommendation. One worker thread
    // computes all four lanes without changing the derived key.
    std::uint32_t lanes = 4, threads = 1, memory = 65536, iterations = 3, version = 0x13, clean = 1;
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_PASSWORD,
                                          const_cast<Byte*>(passphrase.data()), passphrase.size()),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT,
                                          const_cast<Byte*>(salt.data()), salt.size()),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_LANES, &lanes),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_THREADS, &threads),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_MEMCOST, &memory),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ITER, &iterations),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_VERSION, &version),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_EARLY_CLEAN, &clean),
        OSSL_PARAM_construct_end()
    };
    Kdf algorithm(EVP_KDF_fetch(nullptr, "ARGON2ID", nullptr), EVP_KDF_free);
    KdfContext context(algorithm ? EVP_KDF_CTX_new(algorithm.get()) : nullptr, EVP_KDF_CTX_free);
    if (!context || EVP_KDF_derive(context.get(), key.bytes.data(), key.bytes.size(), parameters) != 1)
        crypto_error("Cannot derive Argon2id wallet encryption key");
}

void derive_envelope_key(std::span<const Byte> passphrase, std::span<const Byte> salt,
                         const std::array<Byte, 8>& magic, WalletKey& key) {
    if (magic == WALLET_MAGIC) {
        derive_wallet_key(passphrase, salt, key);
        return;
    }
    // Preserve CPW v1 exactly; include the distinct vault format in the HD KDF salt.
    std::array<Byte, 24> domain_salt{};
    std::copy(magic.begin(), magic.end(), domain_salt.begin());
    std::copy(salt.begin(), salt.end(), domain_salt.begin() + 8);
    derive_wallet_key(passphrase, domain_salt, key);
}

Bytes encrypt_wallet(std::span<const Byte> plaintext, std::span<const Byte> passphrase,
                     const std::array<Byte, 8>& magic = WALLET_MAGIC) {
    if (plaintext.empty() || plaintext.size() > MAX_PRIVATE_PEM_BYTES - WALLET_HEADER - WALLET_TAG)
        throw Error("Invalid encrypted wallet payload size");
    Bytes output(WALLET_HEADER + plaintext.size() + WALLET_TAG);
    std::copy(magic.begin(), magic.end(), output.begin());
    if (RAND_bytes(output.data() + WALLET_SALT, 16) != 1 ||
        RAND_bytes(output.data() + WALLET_NONCE, 12) != 1)
        crypto_error("Cannot generate wallet salt and nonce");
    for (unsigned int i = 0; i < 4; ++i)
        output[WALLET_LENGTH + i] = static_cast<Byte>(plaintext.size() >> (8 * i));
    WalletKey key;
    derive_envelope_key(passphrase, std::span<const Byte>(output).subspan(WALLET_SALT, 16), magic, key);
    Cipher cipher(EVP_CIPHER_fetch(nullptr, "AES-256-GCM", nullptr), EVP_CIPHER_free);
    CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    int aad_size = 0, written = 0, final = 0;
    if (!cipher || !context ||
        EVP_EncryptInit_ex2(context.get(), cipher.get(), key.bytes.data(), output.data() + WALLET_NONCE, nullptr) != 1 ||
        EVP_EncryptUpdate(context.get(), nullptr, &aad_size, output.data(), WALLET_HEADER) != 1 ||
        EVP_EncryptUpdate(context.get(), output.data() + WALLET_HEADER, &written,
                          plaintext.data(), static_cast<int>(plaintext.size())) != 1 ||
        written != static_cast<int>(plaintext.size()) ||
        EVP_EncryptFinal_ex(context.get(), output.data() + WALLET_HEADER + plaintext.size(), &final) != 1 ||
        final != 0 ||
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_AEAD_GET_TAG, WALLET_TAG,
                            output.data() + WALLET_HEADER + plaintext.size()) != 1)
        crypto_error("Cannot encrypt wallet");
    return output;
}

std::size_t decrypt_wallet(std::span<const Byte> input, std::span<const Byte> passphrase,
                           std::span<Byte> plaintext,
                           const std::array<Byte, 8>& magic = WALLET_MAGIC) {
    if (input.size() <= WALLET_HEADER + WALLET_TAG ||
        input.size() > MAX_PRIVATE_PEM_BYTES ||
        !std::equal(magic.begin(), magic.end(), input.begin()))
        throw Error("Invalid or unsupported encrypted wallet format");
    std::uint32_t size = 0;
    for (unsigned int i = 0; i < 4; ++i)
        size |= static_cast<std::uint32_t>(input[WALLET_LENGTH + i]) << (8 * i);
    if (size != input.size() - WALLET_HEADER - WALLET_TAG || plaintext.size() <= size)
        throw Error("Invalid encrypted wallet payload length");
    WalletKey key;
    derive_envelope_key(passphrase, input.subspan(WALLET_SALT, 16), magic, key);
    Cipher cipher(EVP_CIPHER_fetch(nullptr, "AES-256-GCM", nullptr), EVP_CIPHER_free);
    CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    int aad_size = 0, written = 0, final = 0;
    if (!cipher || !context ||
        EVP_DecryptInit_ex2(context.get(), cipher.get(), key.bytes.data(), input.data() + WALLET_NONCE, nullptr) != 1 ||
        EVP_DecryptUpdate(context.get(), nullptr, &aad_size, input.data(), WALLET_HEADER) != 1 ||
        EVP_DecryptUpdate(context.get(), plaintext.data(), &written,
                          input.data() + WALLET_HEADER, static_cast<int>(size)) != 1 ||
        written != static_cast<int>(size) ||
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_AEAD_SET_TAG, WALLET_TAG,
                            const_cast<Byte*>(input.data() + WALLET_HEADER + size)) != 1 ||
        EVP_DecryptFinal_ex(context.get(), plaintext.data() + size, &final) != 1 ||
        final != 0)
        crypto_error("Wallet authentication failed (wrong passphrase or damaged wallet)");
    return size;
}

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
std::size_t read_private_file(const std::filesystem::path& path, PrivateBytes& bytes) {
    return wallet_file::read_private(path, bytes.data, MAX_PRIVATE_PEM_BYTES);
}

void write_private_file(const std::filesystem::path& path, std::span<const Byte> bytes) {
    wallet_file::write_private(path, bytes);
}
#endif
} // namespace

Bytes hd_wallet_envelope::seal(std::span<const Byte> payload,
                              std::span<const Byte> passphrase, std::uint32_t network) {
    if (payload.size() != payload_size(network)) throw Error("Invalid deterministic wallet payload size");
    if (passphrase.size() < MIN_NEW_WALLET_PASSPHRASE_BYTES)
        throw Error("New wallet passphrase must contain at least 12 bytes");
    return encrypt_wallet(payload, passphrase, hd_wallet_magic(network));
}

void hd_wallet_envelope::open(std::span<const Byte> ciphertext, std::span<const Byte> passphrase,
                              std::span<Byte> plaintext, std::uint32_t network) {
    const auto size = payload_size(network);
    if (ciphertext.size() != file_size(network) ||
        decrypt_wallet(ciphertext, passphrase, plaintext, hd_wallet_magic(network)) != size)
        throw Error("Invalid deterministic wallet payload size");
}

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
    return tagged_hash_parts(tag, {data});
}

Hash tagged_hash_parts(std::string_view tag,
                       std::initializer_list<std::span<const Byte>> parts) {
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
        (!tag.empty() && EVP_DigestUpdate(context.get(), tag.data(), tag.size()) != 1)) {
        crypto_error("Cannot compute SHA3-384 hash");
    }
    for (const auto part : parts) {
        if (!part.empty() && EVP_DigestUpdate(context.get(), part.data(), part.size()) != 1)
            crypto_error("Cannot compute SHA3-384 hash");
    }
    if (EVP_DigestFinal_ex(context.get(), output.data(), &output_size) != 1 || output_size != output.size()) {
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

MldsaSeed::MldsaSeed(std::span<const Byte> bytes) {
    if (bytes.size() != MLDSA_SEED_BYTES) throw Error("ML-DSA seed must contain exactly 32 bytes");
    std::copy(bytes.begin(), bytes.end(), bytes_.begin());
    valid_ = true;
}

MldsaSeed::~MldsaSeed() { clear(); }

MldsaSeed::MldsaSeed(MldsaSeed&& other) noexcept
    : bytes_(other.bytes_), valid_(other.valid_) {
    other.clear();
}

MldsaSeed& MldsaSeed::operator=(MldsaSeed&& other) noexcept {
    if (this != &other) {
        clear();
        bytes_ = other.bytes_;
        valid_ = other.valid_;
        other.clear();
    }
    return *this;
}

void MldsaSeed::clear() noexcept {
    OPENSSL_cleanse(bytes_.data(), bytes_.size());
    valid_ = false;
}

std::span<const Byte, MLDSA_SEED_BYTES> MldsaSeed::bytes() const & {
    if (!valid_) throw Error("ML-DSA seed has been moved from");
    return bytes_;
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

KeyPair KeyPair::derive_from_seed(const MldsaSeed& seed) {
    // The owning type checks length before any provider call and rejects a
    // moved-from source. Supplying no seed must never select random keygen.
    const auto bytes = seed.bytes();
    require_crypto();
    PkeyContext context(EVP_PKEY_CTX_new_from_name(nullptr, KEY_NAME, nullptr), EVP_PKEY_CTX_free);
    if (!context || EVP_PKEY_fromdata_init(context.get()) != 1)
        crypto_error("Cannot initialize ML-DSA-65 seed import");
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_ML_DSA_SEED,
                                         const_cast<Byte*>(bytes.data()), bytes.size()),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY* raw = nullptr;
    const auto result = EVP_PKEY_fromdata(context.get(), &raw, EVP_PKEY_KEYPAIR, parameters);
    Pkey key(raw, EVP_PKEY_free);
    if (result != 1 || !key) crypto_error("Cannot restore ML-DSA-65 key from seed");
    validate_private(key.get());
    return KeyPair(std::shared_ptr<void>(key.release(), [](void* value) { EVP_PKEY_free(static_cast<EVP_PKEY*>(value)); }));
}

KeyPair KeyPair::from_seed(const MldsaSeed& seed, const Hash& expected_owner) {
    auto key = derive_from_seed(seed);
    if (key.owner() != expected_owner)
        throw Error("ML-DSA seed does not recover the expected owner");
    return key;
}

std::optional<MldsaSeed> KeyPair::recovery_seed() const {
    const auto public_bytes = public_key();
    auto* key = native_key(key_);
    const auto* gettable = EVP_PKEY_gettable_params(key);
    const auto* available = gettable ? OSSL_PARAM_locate_const(gettable, OSSL_PKEY_PARAM_ML_DSA_SEED) : nullptr;
    if (!available || available->data_type != OSSL_PARAM_OCTET_STRING)
        crypto_error("ML-DSA-65 provider does not expose recovery seed availability");
    MldsaSeed seed;
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_ML_DSA_SEED,
                                         seed.bytes_.data(), seed.bytes_.size()),
        OSSL_PARAM_construct_end()
    };
    if (EVP_PKEY_get_params(key, parameters) != 1)
        crypto_error("Cannot read retained ML-DSA-65 recovery seed");
    // OpenSSL leaves this advertised parameter unmodified when the key has no
    // retained seed. A failed getter is a separate error, handled above.
    if (OSSL_PARAM_modified(&parameters[0]) == 0) return std::nullopt;
    if (parameters[0].return_size != MLDSA_SEED_BYTES)
        crypto_error("Invalid retained ML-DSA-65 recovery seed length");
    seed.valid_ = true;
    const auto regenerated = from_seed(seed, key_commitment(public_bytes));
    if (regenerated.public_key() != public_bytes)
        throw Error("Retained ML-DSA seed does not reproduce the complete public key");
    return std::optional<MldsaSeed>{std::move(seed)};
}

KeyPair KeyPair::load(const std::filesystem::path& file) {
    require_crypto();
    PrivateBytes bytes;
    const auto size = read_private_file(file, bytes);
    auto key = decode_private(std::span<const Byte>(bytes.data).first(size));
    return KeyPair(std::shared_ptr<void>(key.release(), [](void* value) { EVP_PKEY_free(static_cast<EVP_PKEY*>(value)); }));
}

void KeyPair::save(const std::filesystem::path& file) const {
    PrivateBio output(BIO_new(BIO_s_mem()));
    write_private_file(file, encode_private(native_key(key_), output.get()));
}

KeyPair KeyPair::load_encrypted(const std::filesystem::path& file, std::span<const Byte> passphrase) {
    require_crypto();
    PrivateBytes input, plaintext;
    const auto size = read_private_file(file, input);
    const auto length = decrypt_wallet(std::span<const Byte>(input.data).first(size), passphrase, plaintext.data);
    auto key = decode_private(std::span<const Byte>(plaintext.data).first(length));
    return KeyPair(std::shared_ptr<void>(key.release(), [](void* value) { EVP_PKEY_free(static_cast<EVP_PKEY*>(value)); }));
}

void KeyPair::save_encrypted(const std::filesystem::path& file, std::span<const Byte> passphrase) const {
    if (passphrase.size() < MIN_NEW_WALLET_PASSPHRASE_BYTES)
        throw Error("New wallet passphrase must contain at least 12 bytes");
    PrivateBio output(BIO_new(BIO_s_mem()));
    const auto encrypted = encrypt_wallet(encode_private(native_key(key_), output.get()), passphrase);
    write_private_file(file, encrypted);
    try {
        const auto saved = load_encrypted(file, passphrase);
        if (saved.public_key() != public_key()) throw Error("Wallet public key changed");
    } catch (const std::exception& error) {
        // Publication has already happened. Keep the file even when readback
        // fails so the caller can inspect or recover it without losing evidence.
        throw Error(std::string("Wallet was published but verification failed; preserve the file: ") + error.what());
    }
}

Hash KeyPair::rotate_encrypted(const std::filesystem::path& file,
                              std::span<const Byte> old_passphrase,
                              std::span<const Byte> new_passphrase) {
#if defined(__linux__) || defined(__APPLE__)
    require_crypto();
    if (new_passphrase.size() < MIN_NEW_WALLET_PASSPHRASE_BYTES)
        throw Error("New wallet passphrase must contain at least 12 bytes");
    PrivateBytes input, plaintext, verification;
    const auto size = read_private_file(file, input);
    const auto original = std::span<const Byte>(input.data).first(size);
    const auto length = decrypt_wallet(original, old_passphrase, plaintext.data);
    const auto payload = std::span<const Byte>(plaintext.data).first(length);
    const auto key = decode_private(payload);
    const auto owner = key_commitment(export_public(key.get()));
    // Preserve the original PKCS8 bytes, including any retained seed, without
    // converting the provider's private-key representation.
    const auto replacement = encrypt_wallet(payload, new_passphrase);
    const auto verified_size = decrypt_wallet(replacement, new_passphrase, verification.data);
    if (verified_size != length || CRYPTO_memcmp(payload.data(), verification.data.data(), length) != 0)
        throw Error("Replacement wallet did not reproduce the original private key");
    wallet_file::replace_private(file, original, replacement);
    return owner;
#else
    (void)file;
    (void)old_passphrase;
    (void)new_passphrase;
    throw Error("Wallet passphrase rotation requires platform-specific private publication");
#endif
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
    ERR_clear_error();
    const auto result = EVP_PKEY_verify(context.get(), signature.data(), signature.size(), data, message.size());
    // The pinned ML-DSA provider also returns zero on allocation failure.
    // EVP can append a generic signature failure after the fatal queue entry.
    bool failed = result < 0;
    while (const auto error = ERR_get_error()) {
        if (ERR_FATAL_ERROR(error)) failed = true;
    }
    if (failed) throw Error("ML-DSA-65 verification operation failed");
    return result == 1;
}
} // namespace cupid
