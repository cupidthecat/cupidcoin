// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "mldsa_vectors.hpp"
#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/params.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <type_traits>
#include <utility>

#ifdef CUPID_SEED_CLEANSE_TESTING
namespace seed_cleanup {
struct Watch {
    const void* address;
    std::array<cupid::Byte, cupid::MLDSA_SEED_BYTES> expected{};
    std::size_t calls = 0;
    bool matched_before = true;
    bool erased_after = true;
    explicit Watch(std::span<const cupid::Byte, cupid::MLDSA_SEED_BYTES> storage)
        : address(storage.data()) {
        std::copy(storage.begin(), storage.end(), expected.begin());
    }
};
std::array<Watch*, 2> active{};
struct Observe {
    explicit Observe(Watch& first, Watch* second = nullptr) { active = {&first, second}; }
    ~Observe() { active = {}; }
    Observe(const Observe&) = delete;
    Observe& operator=(const Observe&) = delete;
};
} // namespace seed_cleanup

extern "C" void __real_OPENSSL_cleanse(void*, std::size_t);
extern "C" void __wrap_OPENSSL_cleanse(void* pointer, std::size_t size) {
    // Observe only registered disposable seed members, while clear() still owns
    // their live storage. Never inspect a destroyed object or change erasure.
    for (auto* watch : seed_cleanup::active) {
        if (watch && watch->address == pointer) {
            ++watch->calls;
            watch->matched_before = watch->matched_before && size == watch->expected.size() &&
                std::equal(watch->expected.begin(), watch->expected.end(),
                           static_cast<const cupid::Byte*>(pointer));
        }
    }
    __real_OPENSSL_cleanse(pointer, size);
    for (auto* watch : seed_cleanup::active) {
        if (watch && watch->address == pointer) {
            watch->erased_after = watch->erased_after && size == watch->expected.size() &&
                std::all_of(static_cast<const cupid::Byte*>(pointer),
                            static_cast<const cupid::Byte*>(pointer) + size,
                            [](cupid::Byte value) { return value == 0; });
        }
    }
}
#endif

namespace {
using namespace mldsa_test;
using Bio = std::unique_ptr<BIO, decltype(&BIO_free)>;
using Context = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using Pkcs8 = std::unique_ptr<PKCS8_PRIV_KEY_INFO, decltype(&PKCS8_PRIV_KEY_INFO_free)>;
static_assert(!std::is_copy_constructible_v<MldsaSeed>);
static_assert(!std::is_copy_assignable_v<MldsaSeed>);
static_assert(std::is_nothrow_move_constructible_v<MldsaSeed>);
static_assert(std::is_nothrow_move_assignable_v<MldsaSeed>);
static_assert(std::is_nothrow_destructible_v<MldsaSeed>);

template<class Action>
void rejects(Action action, const std::string& label) {
    ++checks;
    try { action(); }
    catch (const Error&) { return; }
    throw Error(label);
}

bool equal_bytes(std::span<const Byte> a, std::span<const Byte> b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

struct TemporaryDirectory {
    std::filesystem::path path;
    TemporaryDirectory() {
        std::array<Byte, 16> nonce{};
        check(RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) == 1, "test entropy");
        path = std::filesystem::temp_directory_path() / ("cupid-seed-recovery-" + hex(nonce));
        check(std::filesystem::create_directory(path), "fresh seed test directory");
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace);
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

int no_password(char*, int, int, void*) { return 0; }

struct SequenceDeleter {
    void operator()(STACK_OF(ASN1_TYPE)* value) const noexcept {
        sk_ASN1_TYPE_pop_free(value, ASN1_TYPE_free);
    }
};

/** Inspect the actual production encoding before a key decoder can re-expand
 * its seed. The pinned provider defaults to the RFC 9881 seed-plus-key form.
 */
void check_saved_pair(const std::filesystem::path& path, const KeygenVector& vector) {
    Bio input(BIO_new_file(path.string().c_str(), "rb"), BIO_free);
    check(static_cast<bool>(input), "open saved official-vector key");
    Pkcs8 encoded(PEM_read_bio_PKCS8_PRIV_KEY_INFO(input.get(), nullptr, no_password, nullptr),
                 PKCS8_PRIV_KEY_INFO_free);
    check(static_cast<bool>(encoded), "decode saved PKCS8 container");
    const unsigned char* data = nullptr;
    int length = 0;
    check(PKCS8_pkey_get0(nullptr, &data, &length, nullptr, encoded.get()) == 1 &&
          data != nullptr && length > 0, "extract saved ML-DSA private encoding");
    const auto* cursor = data;
    std::unique_ptr<STACK_OF(ASN1_TYPE), SequenceDeleter> fields(
        d2i_ASN1_SEQUENCE_ANY(nullptr, &cursor, length));
    check(fields && cursor == data + length && sk_ASN1_TYPE_num(fields.get()) == 2,
          "pinned production encoding contains seed and expanded private key");
    const auto* seed = sk_ASN1_TYPE_value(fields.get(), 0);
    const auto* expanded = sk_ASN1_TYPE_value(fields.get(), 1);
    check(ASN1_TYPE_get(seed) == V_ASN1_OCTET_STRING &&
          ASN1_TYPE_get(expanded) == V_ASN1_OCTET_STRING, "saved key component types");
    const auto* seed_bytes = seed->value.octet_string;
    const auto* private_bytes = expanded->value.octet_string;
    check(ASN1_STRING_length(seed_bytes) == static_cast<int>(MLDSA_SEED_BYTES) &&
          equal_bytes({ASN1_STRING_get0_data(seed_bytes), MLDSA_SEED_BYTES}, vector.seed),
          case_name("saved NIST seed", vector.id));
    check(ASN1_STRING_length(private_bytes) == static_cast<int>(PRIVATE_KEY_BYTES) &&
          equal_bytes({ASN1_STRING_get0_data(private_bytes), PRIVATE_KEY_BYTES}, vector.private_key),
          case_name("saved NIST expanded private key", vector.id));
}

void write_public_fixture(EVP_PKEY* key, const std::filesystem::path& path) {
    Bio output(BIO_new(BIO_s_mem()), BIO_free);
    check(output && PEM_write_bio_PKCS8PrivateKey(output.get(), key, nullptr,
          nullptr, 0, nullptr, nullptr) == 1, "encode public disposable key fixture");
    char* data = nullptr;
    const auto length = BIO_get_mem_data(output.get(), &data);
    check(length > 0, "nonempty disposable key fixture");
    std::ofstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.open(path, std::ios::binary | std::ios::out);
    file.write(data, static_cast<std::streamsize>(length));
    file.close();
    std::filesystem::permissions(path, std::filesystem::perms::owner_read |
        std::filesystem::perms::owner_write, std::filesystem::perm_options::replace);
}

Pkey import_components(std::span<const Byte> seed, std::span<const Byte> public_key,
                       std::span<const Byte> private_key, bool expected, const char* label) {
    Context context(EVP_PKEY_CTX_new_from_name(nullptr, "ML-DSA-65", nullptr), EVP_PKEY_CTX_free);
    check(context && EVP_PKEY_fromdata_init(context.get()) == 1, "component fixture setup");
    std::array<OSSL_PARAM, 4> parameters{};
    std::size_t count = 0;
    const auto append = [&](const char* name, std::span<const Byte> bytes) {
        if (!bytes.empty())
            parameters[count++] = OSSL_PARAM_construct_octet_string(
                name, const_cast<Byte*>(bytes.data()), bytes.size());
    };
    append(OSSL_PKEY_PARAM_ML_DSA_SEED, seed);
    append(OSSL_PKEY_PARAM_PUB_KEY, public_key);
    append(OSSL_PKEY_PARAM_PRIV_KEY, private_key);
    parameters[count] = OSSL_PARAM_construct_end();
    EVP_PKEY* raw = nullptr;
    const auto result = EVP_PKEY_fromdata(context.get(), &raw, EVP_PKEY_KEYPAIR, parameters.data());
    Pkey key(raw, EVP_PKEY_free);
    check((result == 1 && key != nullptr) == expected, label);
    ERR_clear_error();
    return key;
}

void require_seed(const KeyPair& key, std::span<const Byte> expected, const std::string& label) {
    const auto seed = key.recovery_seed();
    check(seed && seed->valid() && equal_bytes(seed->bytes(), expected), label);
    const auto restored = KeyPair::from_seed(*seed, key.owner());
    check(restored.public_key() == key.public_key(), label + " complete public identity");
}

void official_keygen(const Vectors& vectors, const std::filesystem::path& directory) {
    check(vectors.keygen.size() == 25, "all official keygen cases are present");
    for (const auto& vector : vectors.keygen) {
        const MldsaSeed seed(vector.seed);
        const auto owner = key_commitment(vector.public_key);
        const auto key = KeyPair::from_seed(seed, owner);
        check(key.public_key() == vector.public_key, case_name("production NIST public key", vector.id));
        check(key.owner() == owner, case_name("production NIST owner", vector.id));
        const auto path = directory / ("nist-" + std::to_string(vector.id) + ".pem");
        key.save(path);
        check_saved_pair(path, vector);
        const auto loaded = KeyPair::load(path);
        require_seed(loaded, vector.seed, case_name("saved NIST recovery seed", vector.id));
        require_seed(key, vector.seed, case_name("imported NIST recovery seed", vector.id));
    }
}

void seed_value_tests(const Vectors& vectors) {
    for (const auto size : {0U, 1U, 16U, 31U, 33U, 64U})
        rejects([&] { const MldsaSeed seed(Bytes(size, 0x5a)); }, "invalid seed length accepted");

    const auto& vector = vectors.keygen.front();
    auto caller_bytes = vector.seed;
    const MldsaSeed owned(caller_bytes);
    caller_bytes[0] ^= 1;
    check(equal_bytes(owned.bytes(), vector.seed), "seed still borrowed caller storage");
    const MldsaSeed seed(vector.seed);
    auto wrong_owner = key_commitment(vector.public_key);
    wrong_owner[0] ^= 1;
    rejects([&] { (void)KeyPair::from_seed(seed, wrong_owner); }, "wrong expected owner accepted");
    const MldsaSeed other(vectors.keygen.at(1).seed);
    rejects([&] { (void)KeyPair::from_seed(other, key_commitment(vector.public_key)); },
            "different seed recovered the original owner");
    const auto independent_key = [&] {
        const MldsaSeed temporary(vector.seed);
        return KeyPair::from_seed(temporary, key_commitment(vector.public_key));
    }();
    const Bytes lifetime_message{'s','e','e','d','-','l','i','f','e','t','i','m','e'};
    check(independent_key.public_key() == vector.public_key &&
          verify_signature(vector.public_key, independent_key.sign(lifetime_message), lifetime_message),
          "recovered key borrowed the destroyed seed buffer");
    require_seed(independent_key, vector.seed, "recovered key outlives input seed");

    // Zero is a valid fixed test input, not evidence of entropy quality.
    const std::array<Byte, MLDSA_SEED_BYTES> zero{};
    auto reference = generate_seeded_key(zero);
    const auto zero_public = export_key(reference.get(), OSSL_PKEY_PARAM_PUB_KEY, PUBLIC_KEY_BYTES);
    const MldsaSeed zero_seed(zero);
    const auto zero_key = KeyPair::from_seed(zero_seed, key_commitment(zero_public));
    check(zero_key.public_key() == zero_public, "32 zero bytes were rejected or changed");
    require_seed(zero_key, zero, "zero test seed recovery");

    MldsaSeed source(vector.seed);
    MldsaSeed destination(std::move(source));
    check(!source.valid() && destination.valid() && equal_bytes(destination.bytes(), vector.seed),
          "move construction preserves destination and invalidates source");
    rejects([&] { (void)source.bytes(); }, "moved-from seed bytes were exposed");
    rejects([&] { (void)KeyPair::from_seed(source, key_commitment(vector.public_key)); },
            "moved-from seed generated a key");
    MldsaSeed receiver(vectors.keygen.at(1).seed);
    receiver = std::move(destination);
    check(!destination.valid() && equal_bytes(receiver.bytes(), vector.seed), "move assignment identity");
    auto* alias = &receiver;
    receiver = std::move(*alias);
    check(receiver.valid() && equal_bytes(receiver.bytes(), vector.seed), "self move lost seed");
    MldsaSeed invalid(std::move(source));
    check(!invalid.valid() && !source.valid(), "moving invalid seed made it usable");
    receiver = std::move(invalid);
    check(!receiver.valid() && !invalid.valid(), "invalid source assignment did not invalidate destination");
    rejects([&] { (void)receiver.bytes(); }, "invalid assigned seed bytes were exposed");
}

#ifdef CUPID_SEED_CLEANSE_TESTING
void require_erasure(const seed_cleanup::Watch& watch, const char* label) {
    check(watch.calls == 1 && watch.matched_before && watch.erased_after, label);
}

void observed_erasure(const Vectors& vectors) {
    {
        MldsaSeed source(vectors.keygen.front().seed);
        seed_cleanup::Watch erased(source.bytes());
        {
            seed_cleanup::Observe observe(erased);
            MldsaSeed destination(std::move(source));
            check(destination.valid(), "observed move construction");
        }
        require_erasure(erased, "move construction did not erase the live source buffer");
    }
    {
        MldsaSeed source(vectors.keygen.front().seed), destination(vectors.keygen.at(1).seed);
        seed_cleanup::Watch source_erased(source.bytes()), old_destination_erased(destination.bytes());
        {
            seed_cleanup::Observe observe(source_erased, &old_destination_erased);
            destination = std::move(source);
        }
        require_erasure(source_erased, "move assignment did not erase the live source buffer");
        require_erasure(old_destination_erased, "move assignment did not erase old destination bytes");
        check(equal_bytes(destination.bytes(), vectors.keygen.front().seed), "observed move assignment identity");
    }
    {
        std::optional<MldsaSeed> doomed(std::in_place, vectors.keygen.front().seed);
        seed_cleanup::Watch erased(doomed->bytes());
        {
            seed_cleanup::Observe observe(erased);
            doomed.reset();
        }
        require_erasure(erased, "destruction did not erase the live member buffer");
        check(!doomed, "destruction observation did not destroy seed");
    }
}
#endif

void redundant_components(const Vectors& vectors, const std::filesystem::path& directory) {
    const auto& first = vectors.keygen.front();
    const auto& second = vectors.keygen.at(1);
    for (const unsigned int fields : {3U, 5U, 7U}) {
        const std::span<const Byte> pub = (fields & 2U) ? first.public_key : std::span<const Byte>{};
        const std::span<const Byte> priv = (fields & 4U) ? first.private_key : std::span<const Byte>{};
        auto raw = import_components(first.seed, pub, priv, true, "consistent redundant key rejected");
        check(export_key(raw.get(), OSSL_PKEY_PARAM_PUB_KEY, PUBLIC_KEY_BYTES) == first.public_key,
              "redundant public key changed");
        check(export_key(raw.get(), OSSL_PKEY_PARAM_PRIV_KEY, PRIVATE_KEY_BYTES) == first.private_key,
              "redundant expanded private key changed");
        const auto path = directory / ("redundant-" + std::to_string(fields) + ".pem");
        write_public_fixture(raw.get(), path);
        const auto loaded = KeyPair::load(path);
        require_seed(loaded, first.seed, "redundant key recovery");
    }
    (void)import_components(first.seed, second.public_key, first.private_key, false,
                            "seed import accepted different explicit public bytes");
    (void)import_components(first.seed, first.public_key, second.private_key, false,
                            "seed import accepted different explicit expanded private bytes");
    (void)import_components(first.seed, {}, second.private_key, false,
                            "seed import accepted a different expanded key without explicit public bytes");
}

void backup_roundtrips(const Vectors& vectors, const std::filesystem::path& directory) {
    const auto& vector = vectors.keygen.front();
    const Bytes passphrase{'p','u','b','l','i','c','-','s','e','e','d','-','t','e','s','t'};
    const Bytes message{'r','e','c','o','v','e','r',0,0xff};
    const MldsaSeed seed(vector.seed);
    const auto recovered = KeyPair::from_seed(seed, key_commitment(vector.public_key));
    const auto encrypted = directory / "recovered.cpw";
    recovered.save_encrypted(encrypted, passphrase);
    const auto loaded = KeyPair::load_encrypted(encrypted, passphrase);
    require_seed(loaded, vector.seed, "encrypted recovered key seed");
    check(verify_signature(vector.public_key, loaded.sign(message), message),
          "encrypted recovered key cannot authorize with the original owner");
    rejects([&] { recovered.save_encrypted(encrypted, passphrase); }, "recovery overwrote existing backup");
    require_seed(KeyPair::load_encrypted(encrypted, passphrase), vector.seed, "preserved existing backup seed");

    auto expanded = import_components({}, vector.public_key, vector.private_key, true,
                                      "expanded-only fixture import");
    const auto expanded_path = directory / "expanded.pem";
    write_public_fixture(expanded.get(), expanded_path);
    const auto expanded_key = KeyPair::load(expanded_path);
    check(expanded_key.public_key() == vector.public_key && !expanded_key.recovery_seed(),
          "expanded-only key falsely reported a recoverable seed");
    const auto expanded_saved = directory / "expanded-saved.pem";
    expanded_key.save(expanded_saved);
    const auto expanded_reloaded = KeyPair::load(expanded_saved);
    check(expanded_reloaded.public_key() == vector.public_key && !expanded_reloaded.recovery_seed(),
          "full plaintext backup fabricated an original seed");
    const auto expanded_encrypted = directory / "expanded.cpw";
    expanded_key.save_encrypted(expanded_encrypted, passphrase);
    const auto full_backup = KeyPair::load_encrypted(expanded_encrypted, passphrase);
    check(full_backup.public_key() == vector.public_key && !full_backup.recovery_seed(),
          "full encrypted backup fabricated an original seed");
    check(verify_signature(vector.public_key, full_backup.sign(message), message),
          "expanded-only full backup lost signing capability");

    const auto generated = KeyPair::generate();
    const auto retained = generated.recovery_seed();
    check(retained && retained->valid(), "pinned default provider did not retain generated seed");
    const auto generated_restored = KeyPair::from_seed(*retained, generated.owner());
    check(generated_restored.public_key() == generated.public_key(), "generated seed changed public identity");
    const auto generated_path = directory / "generated.cpw";
    generated.save_encrypted(generated_path, passphrase);
    require_seed(KeyPair::load_encrypted(generated_path, passphrase), retained->bytes(),
                 "encrypted generated seed");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw Error("usage: seed_recovery_tests FIXTURE");
        require_crypto();
        const auto vectors = load_vectors(argv[1]);
        TemporaryDirectory directory;
        official_keygen(vectors, directory.path);
        seed_value_tests(vectors);
#ifdef CUPID_SEED_CLEANSE_TESTING
        observed_erasure(vectors);
#endif
        redundant_components(vectors, directory.path);
        backup_roundtrips(vectors, directory.path);
        std::cout << "seed_recovery: " << checks
                  << " checks passed; 25 official keygen cases, actual saved seed/expanded bytes, "
                     "identity checks and full-backup fallback";
#ifdef CUPID_SEED_CLEANSE_TESTING
        std::cout << "; registered live-buffer erasure observations";
#endif
        std::cout << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "seed_recovery: " << error.what() << '\n';
        return 1;
    }
}
