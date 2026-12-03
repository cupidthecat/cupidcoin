// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/crypto.hpp"
#include "data/wallet_v1_fixture.hpp"

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/pem.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string_view>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {
using namespace cupid;

std::size_t checks = 0;

void check(bool condition, const char* message) {
    ++checks;
    if (!condition) throw Error(message);
}

template <typename Action>
void rejects(Action action, const char* message) {
    ++checks;
    try {
        action();
    } catch (const Error&) {
        return;
    }
    throw Error(message);
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        std::array<Byte, 16> nonce{};
        check(RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) == 1, "Test entropy unavailable");
        path = std::filesystem::temp_directory_path() / ("cupidcoin-crypto-" + hex(nonce));
        check(std::filesystem::create_directory(path), "Cannot create fresh test directory");
#ifndef _WIN32
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace);
#endif
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    std::filesystem::path path;
};

void replace_file(const std::filesystem::path& path, std::string_view text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    output.flush();
    check(output.good(), "Cannot write test fixture");
}

bool openssl_verify(std::span<const Byte> public_key, std::span<const Byte> signature,
                    std::span<const Byte> message, std::span<const Byte> signing_context) {
    using Context = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using Algorithm = std::unique_ptr<EVP_SIGNATURE, decltype(&EVP_SIGNATURE_free)>;
    Context import(EVP_PKEY_CTX_new_from_name(nullptr, "ML-DSA-65", nullptr), EVP_PKEY_CTX_free);
    check(import && EVP_PKEY_fromdata_init(import.get()) == 1, "ACVP key import initialization");
    OSSL_PARAM key_parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY,
                                         const_cast<Byte*>(public_key.data()), public_key.size()),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY* raw = nullptr;
    const auto imported = EVP_PKEY_fromdata(import.get(), &raw, EVP_PKEY_PUBLIC_KEY, key_parameters);
    Key key(raw, EVP_PKEY_free);
    check(imported == 1 && key, "ACVP public key import");
    Context context(EVP_PKEY_CTX_new_from_pkey(nullptr, key.get(), nullptr), EVP_PKEY_CTX_free);
    Algorithm algorithm(EVP_SIGNATURE_fetch(nullptr, "ML-DSA-65", nullptr), EVP_SIGNATURE_free);
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
                                         const_cast<Byte*>(signing_context.data()), signing_context.size()),
        OSSL_PARAM_construct_end()
    };
    check(context && algorithm &&
          EVP_PKEY_verify_message_init(context.get(), algorithm.get(), parameters) == 1,
          "ACVP verification initialization");
    return EVP_PKEY_verify(context.get(), signature.data(), signature.size(),
                           message.data(), message.size()) == 1;
}

void hash_tests() {
    // Expected digests were computed independently with Python hashlib.sha3_384.
    check(hex(tagged_hash("CupidCoin/test/v1", Bytes{'a', 'b', 'c'})) ==
          "402583e3829c57f8e4d32c1cbe63b0e805e38b68503c314284a3a5a06ea843d3aa76b6bf95ca51c73e4cc8c523ea5c9a",
          "Tagged hash disagrees with independent SHA3-384 vector");
    check(hex(tagged_hash("", {})) ==
          "5c3577c1e3caed412fcbd83acbe2dadd09253e2e582c0b4fee5d8e6bab8b3359ab889baf1abd5e8ead09b80bd1bfb282",
          "Empty tagged hash vector");
    const Bytes first{'a'}, second{'b', 'c'};
    check(hex(tagged_hash_parts("CupidCoin/test/v1", {first, {}, second})) ==
          "402583e3829c57f8e4d32c1cbe63b0e805e38b68503c314284a3a5a06ea843d3aa76b6bf95ca51c73e4cc8c523ea5c9a",
          "Segmented hash disagrees with the independent concatenated vector");
    check(tagged_hash_parts("", {}) == tagged_hash("", {}),
          "No segments must hash the empty transcript");
    check(tagged_hash("a", Bytes{'b', 'c'}) != tagged_hash("ab", Bytes{'c'}),
          "Tag length does not separate ambiguous concatenations");
    check(tagged_hash(std::string_view("a\0b", 3), Bytes{'c'}) != tagged_hash("a", Bytes{'c'}),
          "Embedded NUL in hash tag was truncated");
    rejects([] { (void)key_commitment(Bytes(PUBLIC_KEY_BYTES - 1)); }, "Short key commitment accepted");
    rejects([] { (void)key_commitment(Bytes(PUBLIC_KEY_BYTES + 1)); }, "Long key commitment accepted");
}

void signature_tests() {
    auto key = KeyPair::generate();
    auto other = KeyPair::generate();
    auto public_key = key.public_key();
    const Bytes message{0x00, 0xff, 0x80, 0x01, 0x00, 0x42};
    auto signature = key.sign(message);
    check(public_key.size() == PUBLIC_KEY_BYTES, "Wrong public key size");
    check(signature.size() == SIGNATURE_BYTES, "Wrong signature size");
    check(verify_signature(public_key, signature, message), "Valid signature rejected");
    check(key.owner() == key_commitment(public_key), "Wallet owner disagrees with key commitment");
    check(key.owner() != other.owner(), "Distinct keys have the same owner");

    auto changed_message = message;
    changed_message[0] ^= 1;
    check(!verify_signature(public_key, signature, changed_message), "Modified message accepted");
    check(!verify_signature(other.public_key(), signature, message), "Wrong public key accepted");
    auto changed_key = public_key;
    changed_key[0] ^= 1;
    check(!verify_signature(changed_key, signature, message), "Modified public key accepted");
    auto changed_signature = signature;
    changed_signature[0] ^= 1;
    check(!verify_signature(public_key, changed_signature, message), "Modified signature accepted");
    changed_signature = signature;
    changed_signature.back() = 0xff;
    check(!verify_signature(public_key, changed_signature, message), "Malformed signature hint accepted");

    signature.pop_back();
    check(!verify_signature(public_key, signature, message), "Short signature accepted");
    signature.push_back(0);
    signature.push_back(0);
    check(!verify_signature(public_key, signature, message), "Long signature accepted");
    signature = key.sign(message);
    public_key.pop_back();
    check(!verify_signature(public_key, signature, message), "Short public key accepted");
    public_key.push_back(0);
    public_key.push_back(0);
    check(!verify_signature(public_key, signature, message), "Long public key accepted");
    check(!verify_signature({}, {}, {}), "Empty witness accepted");

    const Bytes empty;
    check(verify_signature(key.public_key(), key.sign(empty), empty), "Empty message signature rejected");
    Bytes large(32'768, 0xa5);
    auto large_signature = key.sign(large);
    check(verify_signature(key.public_key(), large_signature, large), "Large message signature rejected");
    large.back() ^= 1;
    check(!verify_signature(key.public_key(), large_signature, large), "Modified large message accepted");

    const auto correct = std::span<const Byte>(
        reinterpret_cast<const Byte*>(SIGNING_CONTEXT.data()), SIGNING_CONTEXT.size());
    check(openssl_verify(key.public_key(), signature, message, correct), "Wrapper signature has wrong context");
    check(!openssl_verify(key.public_key(), signature, message, Bytes{'x'}), "Wrong signing context accepted");
}

void wallet_tests() {
    TemporaryDirectory directory;
    const auto path = directory.path / "wallet.pem";
    auto key = KeyPair::generate();
    key.save(path);
    check(std::filesystem::file_size(path) > 0, "Wallet was not saved");
#ifndef _WIN32
    struct stat status{};
    check(::stat(path.c_str(), &status) == 0 && (status.st_mode & 0777) == 0600,
          "Saved wallet permissions are not 0600");
#endif
    auto loaded = KeyPair::load(path);
    check(loaded.public_key() == key.public_key(), "Loaded wallet changed the public key");
    const Bytes message{0x43, 0x55, 0x50};
    check(verify_signature(key.public_key(), loaded.sign(message), message), "Loaded key cannot sign");
    rejects([&] { key.save(path); }, "Saving overwrote an existing wallet");
    check(KeyPair::load(path).public_key() == key.public_key(), "Failed overwrite changed wallet");
    rejects([&] { (void)KeyPair::load(directory.path / "absent.pem"); }, "Missing wallet accepted");

    {
        std::ofstream append(path, std::ios::binary | std::ios::app);
        append << "trailing data\n";
    }
    rejects([&] { (void)KeyPair::load(path); }, "Trailing wallet data accepted");

    const auto malformed = directory.path / "malformed.pem";
    key.save(malformed);
    replace_file(malformed, "-----BEGIN PRIVATE KEY-----\ninvalid\n-----END PRIVATE KEY-----\n");
    rejects([&] { (void)KeyPair::load(malformed); }, "Malformed PEM accepted");
    replace_file(malformed, "");
    rejects([&] { (void)KeyPair::load(malformed); }, "Empty wallet accepted");
    replace_file(malformed, std::string(65'537, 'x'));
    rejects([&] { (void)KeyPair::load(malformed); }, "Oversized wallet accepted");

    const auto wrong = directory.path / "wrong-algorithm.pem";
    key.save(wrong);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> ed25519(
        EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), EVP_PKEY_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> pem(BIO_new(BIO_s_mem()), BIO_free);
    check(ed25519 && pem &&
          PEM_write_bio_PKCS8PrivateKey(pem.get(), ed25519.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1,
          "Cannot create wrong-algorithm fixture");
    char* contents = nullptr;
    const auto count = BIO_get_mem_data(pem.get(), &contents);
    check(count > 0, "Empty wrong-algorithm fixture");
    replace_file(wrong, std::string_view(contents, static_cast<std::size_t>(count)));
    OPENSSL_cleanse(contents, static_cast<std::size_t>(count));
    rejects([&] { (void)KeyPair::load(wrong); }, "Non-ML-DSA wallet accepted");

#ifndef _WIN32
    const auto private_path = directory.path / "private.pem";
    key.save(private_path);
    check(::chmod(private_path.c_str(), 0644) == 0, "Cannot change test permissions");
    rejects([&] { (void)KeyPair::load(private_path); }, "World-readable wallet accepted");
    check(::chmod(private_path.c_str(), 0600) == 0, "Cannot restore test permissions");
    const auto symlink = directory.path / "link.pem";
    std::filesystem::create_symlink(private_path, symlink);
    rejects([&] { (void)KeyPair::load(symlink); }, "Wallet symbolic link accepted");
    rejects([&] { key.save(symlink); }, "Saving followed wallet symbolic link");
    const auto hardlink = directory.path / "hardlink.pem";
    std::filesystem::create_hard_link(private_path, hardlink);
    rejects([&] { (void)KeyPair::load(private_path); }, "Wallet with multiple hard links accepted");
#endif
}

void encrypted_wallet_tests() {
    TemporaryDirectory directory;
    const auto path = directory.path / "wallet.cpw";
    const auto backup = directory.path / "backup.cpw";
    const Bytes passphrase{'t','e','s','t',' ','p','a','s','s','p','h','r','a','s','e'};
    const Bytes wrong{'w','r','o','n','g'};
    auto key = KeyPair::generate();
    rejects([&] { key.save_encrypted(path, wrong); }, "Short new passphrase accepted");
    check(!std::filesystem::exists(path), "Short passphrase created an encrypted wallet");
    key.save_encrypted(path, passphrase);
    key.save_encrypted(backup, passphrase);
    auto read = [](const auto& file) {
        std::ifstream input(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto original = read(path);
    const auto second = read(backup);
    check(original.size() > 56 && original.substr(0, 6) == "CUPWLT", "Encrypted wallet header");
    check(original.substr(8, 16) != second.substr(8, 16) &&
          original.substr(24, 12) != second.substr(24, 12), "Wallet salt or nonce reused");
    check(original.find("BEGIN PRIVATE KEY") == std::string::npos, "Plaintext key exposed");
    auto loaded = KeyPair::load_encrypted(path, passphrase);
    check(loaded.owner() == key.owner(), "Encrypted wallet changed owner");
    const Bytes message{'p','a','y'};
    check(verify_signature(key.public_key(), loaded.sign(message), message), "Encrypted wallet cannot sign");
    check(KeyPair::load_encrypted(backup, passphrase).owner() == key.owner(), "Backup changed wallet owner");
    rejects([&] { (void)KeyPair::load_encrypted(path, wrong); }, "Wrong passphrase accepted");
    rejects([&] { (void)KeyPair::load_encrypted(path, {}); }, "Empty passphrase accepted");
    rejects([&] { (void)KeyPair::load_encrypted(path, Bytes(MAX_WALLET_PASSPHRASE_BYTES + 1, 'x')); },
            "Oversized passphrase accepted");
    rejects([&] { (void)KeyPair::load(path); }, "Encrypted wallet accepted as plaintext");
    rejects([&] { key.save_encrypted(path, passphrase); }, "Encrypted wallet overwritten");
    check(read(path) == original, "Failed overwrite changed encrypted wallet");
    for (auto offset : {std::size_t{0}, std::size_t{6}, std::size_t{8}, std::size_t{24},
                        std::size_t{36}, std::size_t{40}, original.size() - 1}) {
        auto changed = original;
        changed[offset] ^= 1;
        replace_file(path, changed);
        rejects([&] { (void)KeyPair::load_encrypted(path, passphrase); }, "Tampered wallet accepted");
    }
    replace_file(path, original.substr(0, original.size() - 1));
    rejects([&] { (void)KeyPair::load_encrypted(path, passphrase); }, "Truncated encrypted wallet accepted");
    replace_file(path, original + 'x');
    rejects([&] { (void)KeyPair::load_encrypted(path, passphrase); }, "Trailing encrypted wallet data accepted");
    replace_file(path, std::string(65'537, 'x'));
    rejects([&] { (void)KeyPair::load_encrypted(path, passphrase); }, "Oversized encrypted wallet accepted");
    replace_file(path, original);
#ifndef _WIN32
    struct stat status{};
    check(::stat(path.c_str(), &status) == 0 && (status.st_mode & 0777) == 0600,
          "Encrypted wallet permissions are not 0600");
    check(::chmod(path.c_str(), 0644) == 0, "Cannot change encrypted wallet permissions");
    rejects([&] { (void)KeyPair::load_encrypted(path, passphrase); }, "World-readable encrypted wallet accepted");
    check(::chmod(path.c_str(), 0600) == 0, "Cannot restore encrypted wallet permissions");
    const auto symlink = directory.path / "link.cpw";
    std::filesystem::create_symlink(path, symlink);
    rejects([&] { (void)KeyPair::load_encrypted(symlink, passphrase); }, "Encrypted wallet symlink accepted");
    rejects([&] { key.save_encrypted(symlink, passphrase); }, "Encrypted save followed a symlink");
    check(read(path) == original, "Encrypted save changed symlink target");
    const auto fifo = directory.path / "fifo.cpw";
    check(::mkfifo(fifo.c_str(), 0600) == 0, "Cannot create FIFO fixture");
    rejects([&] { (void)KeyPair::load_encrypted(fifo, passphrase); }, "Wallet FIFO accepted");
    const auto shared = directory.path / "shared";
    std::filesystem::create_directory(shared);
    check(::chmod(shared.c_str(), 0777) == 0, "Cannot set shared directory fixture permissions");
    rejects([&] { key.save_encrypted(shared / "wallet.cpw", passphrase); },
            "Wallet creation accepted an unsafe parent directory");
    check(!std::filesystem::exists(shared / "wallet.cpw"), "Wallet created in shared directory");
#endif
    for (const auto& entry : std::filesystem::directory_iterator(directory.path))
        check(!entry.path().filename().string().starts_with(".cupid-wallet-"),
              "Temporary wallet file leaked after publication or rejection");
}

void encrypted_wallet_vector_tests() {
    // The reference Argon2 library and Libgcrypt produced these bytes without
    // calling CupidCoin's encryption code. A round trip alone cannot pin v1.
    TemporaryDirectory directory;
    const auto path = directory.path / "public-fixture.cpw";
    const auto encoded = unhex(std::string(test_data::WALLET_V1_FILE_HEX));
    const auto public_key = unhex(std::string(test_data::WALLET_V1_PUBLIC_KEY_HEX));
    const Bytes passphrase(test_data::WALLET_V1_PASSPHRASE.begin(),
                           test_data::WALLET_V1_PASSPHRASE.end());
    const auto write_fixture = [&](const Bytes& bytes) {
        replace_file(path, std::string_view(
            reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    };
    write_fixture(encoded);
#ifndef _WIN32
    check(::chmod(path.c_str(), 0600) == 0, "Cannot restrict public fixture permissions");
#endif
    const auto loaded = KeyPair::load_encrypted(path, passphrase);
    check(loaded.public_key() == public_key, "Independent wallet fixture changed public key");
    check(hex(loaded.owner()) == test_data::WALLET_V1_OWNER_HEX,
          "Independent wallet fixture changed owner commitment");
    const Bytes message{'f','i','x','t','u','r','e',0,0xff};
    check(verify_signature(public_key, loaded.sign(message), message),
          "Independent wallet fixture cannot sign");
    auto wrong_passphrase = passphrase;
    wrong_passphrase.back() ^= 1;
    rejects([&] { (void)KeyPair::load_encrypted(path, wrong_passphrase); },
            "Independent wallet fixture accepted a wrong passphrase");
    for (const auto offset : {std::size_t{8}, std::size_t{24}, std::size_t{40},
                              encoded.size() - 1}) {
        auto tampered = encoded;
        tampered[offset] ^= 1;
        write_fixture(tampered);
        rejects([&] { (void)KeyPair::load_encrypted(path, passphrase); },
                "Independent wallet fixture accepted tampering");
    }
    // A valid GCM tag for these bytes without the wallet header must fail.
    auto unauthenticated_header = encoded;
    const auto no_aad_tag = unhex(std::string(test_data::WALLET_V1_NO_AAD_TAG_HEX));
    std::copy(no_aad_tag.begin(), no_aad_tag.end(),
              unauthenticated_header.end() - static_cast<std::ptrdiff_t>(no_aad_tag.size()));
    write_fixture(unauthenticated_header);
    rejects([&] { (void)KeyPair::load_encrypted(path, passphrase); },
            "Wallet fixture accepted a tag that omits authenticated header bytes");
}

void nist_vector_tests() {
    // NIST ACVP-Server, commit c719d09ba78c58c8a2083f0967c23fafb2e088bc.
    // gen-val/json-files/ML-DSA-sigVer-FIPS204/internalProjection.json, tgId 3, tcId 32.
    // External pure ML-DSA-65; upstream testPassed is true. Only public test data is included.
    // https://github.com/usnistgov/ACVP-Server/blob/c719d09ba78c58c8a2083f0967c23fafb2e088bc/gen-val/json-files/ML-DSA-sigVer-FIPS204/internalProjection.json
    const auto public_key = unhex(
        "67264A5BEAF8FB75B53E74030E6500CF14C0FCF8AA2E8381D9F0BDA45DBE1AE38E3E11BCE83EDF58FC818D926D4EDA0C"
        "A990D7B06E3668B676D01BD93FA11849306F3F8812B0F96F9D2574717BC509098B330511A92B0AB5F2A0F65E893846C3"
        "7F28EEF80543E181491362A79C6ACBBB8EFC70D88D98101EE6610F856824263C52F24F963795C304A07F9ED3388A80C9"
        "619FE8E5B4A083E01585DF5549662D8B0ED8C1D0BCE4650A49833D8F63CF15887466A6EB23C8715DCEF3EC68720EB540"
        "699E1ED2CF54C916C665E3F515E6C8970FE0CCCBE983EEBFE6A0DBD84C06F6CD4C51B94BCE9353E47AFC51194D8B24FA"
        "3AB6D01C4844EB75CEAD3E7D543A29EE7FBF43F64916CE9E7341221BB3D4BFCBF7BC04379324F055DBBB7C9A6EFB8324"
        "B047D7CE28F1F946FEC11C2DCA53515346C099B462075DC578BC3D6B4728E4E410D244056A2FD65AB48D84A2A2F8DF14"
        "31729C13EB99E910E76FD6835AD16550B2B8C5563105CA3944A156CEA07EFE3607EFEB21F98EC62415207F712DB89CF0"
        "F1E6773A2BA01D642A3381579E0BB5859A5688BE4DD6D66B3A8A9F2AA05E25A224691E9E5112C84ACEAA0180A15A0C33"
        "7929867F6629B98DDD2C8DBCA4DBF17FBB5D521A6C73AC65D9C47DBF7CE7E3867C56FC31474C3142FF94D0021315447F"
        "F255B92905D71E80507B7E1DD4E3C1164AD5A26BE79689815323ABE3B5D14476082FFC2595FA5F16EBB095211528236D"
        "B721046E02951835ADD4F79F07C3084DEF1A27303A6B820FA9391A61E4D06604906DE1FE1A874AB4E2ADDB73CF0CA5A1"
        "6FC01C4839272D0C60D0A01D0F21C11E4184A353E236A44857EABA3FADA9DAC93FBCEA0D0FF721852193F245DAB3D7F8"
        "B0686442A9BAF3937118A6A7B112C5F677DE4512C39E83096DB19DDF0268E98EBAF656D1345891D8D9B06E315D1CCE70"
        "9BF9F0F4175C7A9E6B7F0F47C85559B12770F3349331588D754CB7BB4F27B3864873CB553DFF231CDB30092CC51D48D9"
        "2D763572463996EB93708A24D2DF7E0C9C09525D636250AA9BFB640D4F2F5536F7DE05F07475278E002FB36479F82F70"
        "FA55ADD502E012084A9FD98A2880471A5139A3A65119CF5360BCD070386BDEABCE8CB5CE098D8C6B161DC4981939FA01"
        "BEE507B79549ACAE90B8A3F12AF6CC5027FA919C936371A396CF1FA32B204D1880AFE4930406433A88856DDF076A5192"
        "61C6386A039B2EEC13F2D539035FED909DC1BDF04A8F3D45CEDC62E3DDF22D58699C7F309A348D762D83C1B2480E468A"
        "D97CBEAA17E0B353AAE464E58D8E128796DC4EACEDFC8AA6202D887D5D4FFC29650274152EA6EDBEE48EF32F6357A219"
        "26BE5ACBAE642EE25699883887B77611975AC65411263E93060169EA9425E8D9FA14CB76728225626CDEB500F3DF6436"
        "14B3C302D7D9994E3FF3A0A04C7AC127AAFAD887636D0BC085757F55A87B502D3FAD3DC14D85141A95721B82BA87793B"
        "509D2744F46AAB78EB99ADF24831AEBBA9704C8E259A5F9B71AA7BE98C37779D536D31BF3D60828941773E202CD519D7"
        "71971DC75511ED6D40559BEB9209E8D675F0586B5C124C20FE5CFAF016998B72BFFDEE65A1EE1CE7B3EAB34AD50AA083"
        "C2246204CBA272BF4F2996E550F6204D5642EAA4DECDA063458D11EB90A682171768ACA0DCD99F8D6521E76D335BD406"
        "2C7105E57FEFBC18669430EFF45DFE37B10EF176B343711CEE68C5BE5305159472A297466945FE1C8B03DE21E26C4E23"
        "F4762369F7B195855E144AD7EDBC004143E3E56DC73E3729BB461A2A1824FA1225F6D451D0847EFE86762D11CB475A1A"
        "739E9AE39D0C98B08CC40B226287F8F8EFBAB9D9A3E2B5615455B6EB136F86B282F38A3DB8E98A1BF993F92A61678AEE"
        "B180E153764365D8AF02E7F0A75F8309C312BCD86939CE18B0C66DA4FE7ED0A40BD438B94638667E4F41F3C80D89E9B3"
        "38A30E872F1F21784F3B8C33B3D374ABEC48DED190F4A72AACB294662974B986136531843ED6AD9D87BA8DA2D3927D4F"
        "FCF43A29AE21B6A2724BDAD15ECF12C8489402FFAA85822C768BC035810968AB58D85B441211484D8F3F7C7237EC6C40"
        "DC2152F504746111E0022D81FE7C8814CE09DC74D000805F00CCB8FB2ECAB55CFE0B3B9CC54B68E0CA77CD7DB4A76877"
        "A846FE38F96A60CF8E1C33AD8639F6B32315F5A0DF7E3C5FC934DBD6B30FF2F029B986F8B78CF2B1B567A81EAC0B69A5"
        "344AC5E042D791CA4E1B88B07C77D49183BFDCDA282042ECC5B07D2C569DCC3859F25FA7D93E438A9A5182BA68066853"
        "BB3086AB40CDD2BE7F6332DB3E8CC8A696F4105F5400DC4D5A265C15B7AD5AAEBD51A3B5CFB013651AD4E7E80D64DD16"
        "75B91C7BA617E53CD11E61A1C8CFA979B54262B38C5785A3318E3B4847E8D2F7709B74BCDF5B54A183756C29CB91204F"
        "09911CD43B97B041475555A1528FEC48EE5A2829E1C6F1D9AA4998D316391CF0EF493BFF32B393F30DB4705861B00B23"
        "BB70F129156C5290916B1FF5FB9C1103C7BFDEC4DCE753A79E00A3117A5D3EEA3DF41FAB209AAA3840AAEA7578E5C384"
        "193380DD4494C92313B11F7A9F0CE122033599628DBF793282F69B797AEC614649A8FF904E055771725495F7F18E2CC1"
        "5BA8FC51716FA13DEB18A246B12E9051FCE3F3AA6785C8B011ADCA85DE512D5EE6F636655AE46E79B1CC8162C1A6EB9E"
        "54921EC31B0D479CC8354DB338E76930B8C3973010F63457441262D3DB7F4AB8");
    const auto signature = unhex(
        "2434D49149324AA5BAC251E8AE96912B21E0314123137C670503820E79AF94AC06E889EC467FCCE9F582090E232B36F1"
        "DE0F74329529E4CB23EBA67B5896416010414EFDEBA3A1E773DC34818E16CE4AF0DC72339B1307C327EC5465E2FE9232"
        "ABF3A89EBD88005B8C11D7E72212FA6885261E6389C748A6C302F83539963A3F73F764E1D1E2AAAAB382D8E1C20E0564"
        "73EB61637084B12BC88097CA5FEBB7DFBCED805E5842111257A4E1FE6FE61D05676462074EE10EA57F618577227C3B94"
        "C089F70334A6EC8470C621914597A31EF753925A436E3367DC0525F6C6283625DA44892D2AD2818A6A4D795C3C2F57A2"
        "4E3BD653DD619DBF33D6615C4F9802FE485CE796EB834D25875FEE61AB167B8FB439BC712B6464E0637DEFF382EFD2F0"
        "5AE1B8A138302EC98786C0E3966E5F788D5B18ED45658834C4A9763253CF57B1B134AD8FE7FC9F8F4B06B4F1460C3259"
        "E2A91C69982A050A49104EDE4651997418EBFE3395207589A8950E16AEE81489CC8D76544557889E68DA2E32C86897F6"
        "8739B95E341C00EDD300379ACB4F67BD8AD448615D788483180C4B0C4692CECCB38F1486FD923FA56DF52C6B824F3EBA"
        "574FDD7F05F9DA754BB13CFA8B55A08BE6E70BCBCE1AA0F1A7154187009A51B63442718886CBBB770F1B4841F5A2C031"
        "E70EB76EF93C7DE719BB97EE54E1D7083E61C2265FE361CF96535D8A445BFF7D08D2FBDA065F0FCE250AFD7B798E1A30"
        "50DAF046245A2E5DBE5220B6386F23608509F7CA8189EEF059B2E78BA76F9FBD5684927D656C152D3C94458625ADE010"
        "561C535A94737D9B9D8F5E690689DD886F1B335CC0C29126F9F05D0A95334670155147982D4DC1B2E87F7765B8CF22A0"
        "289AE28E1D258B7BCAB6A1C71C66911546406C2C38181078F1290E244D6DC95DEF945948DBD9D1E85F15EEFC89E335D6"
        "420EFA98EB3234B86EC374831B401ABC535BB6D7FC89B7199BE302F3D05F357BE8559A547D2163B1DC7305D82D02FA12"
        "7EDB55FE99AC2D98D277529A96CA8E6CB6239A90D98B9FE3977767FF37E0524B196CE1F71F185656588E880BA279AFBA"
        "CDF5CACD8D3EDB1786367EDEAC2B16C0DDFF5B6D6F33123CB54530CDFEF7B5C140727175535D5EF985909479F1DDB0BF"
        "6F4B621B958C1BE8F36D36C2CF0E250A0933B28CE9B299E36AC77FFEA7DF8B769E12D0E89526B03D52C27C9AB73DA0C7"
        "ECEA9E0F87ED64D76D5509E8BED460EFF1FD9AF5FEF7B2CC24B7B36EAB62333C080481E4221F286C98C203D9427980B8"
        "07015DEF28A91313052747FB1DE4E1AEAFC22DC14C9E2D3139EC5E02AE9373D3049E7EEE05943680DE26D46B4941DA9D"
        "13F1F5A97F05F58CFDEA71BE890BA8929098E73A86978BE83A18250E45D28587F59A226DA4BA88F24B83CFF9D2A94850"
        "A9F80C37CA7FDFF87C61329E4CBFF7404CC74D30CB751A8E37690386331F961936D18854E960B049274091BF5053EA1A"
        "804DB7837647097C91C3FD3B30058E5FEBCD07050ABB5361CC3E9E562A710A3341FB23B8CF7B1790A7C59CEE270514E8"
        "FCF6B0C9D32F57B5B891E82513A02E54438D13D2F49613407BED40D124A68DAD3F210633ACB122069F20EBBD0890E8A9"
        "BDA597231215EE14ED5E407FB368A4752824F6C697ED2C1ED723D886DBC15EC13CCE102A5C7C98896C3C45E63B2346E3"
        "E4E404464A91A218F3BB6286213505C089005C4657C3A32E50C3F0D6DD0DA2CA17E6F1F44F5BFE4BE6A9C78C9D7C7701"
        "C3266409C8DAD7A192922685520CC0093DD0F380960DF8898BCB68C6DCD62304C24ACC2B3333982D285613F396B492EE"
        "814C78D4BD1BCF40B5D2317CDFB4B849353B8C76810726F86DE0E43E32C3CB21F09B908266067B4F525710A6251F49CC"
        "59EDDCBF656C13CAF518F5B2D5DB31D10C69E344E24B0A1D088F1178914300673DB8182E5EAA95C2867F9982816B2A02"
        "C6A6E1227FC36B77E1A46730C3AA16CFE93BDF134409F45D513326ED92E3E412AC8F9141DF99FB6AA4AB22302809CCDA"
        "E4A3B173C716EF8E1EBCB4EDBA8952B819E1A74EE856A2C51C09F6BFAF87000B7DAD58571D78E113AB1C34E2C278E8FF"
        "15E3DCFF61FB41F378CC3C1FF323F0BC4A37367A68501C477FB3ECB22652B4AEEA33E8535EAAF2263D2D43CCD2FC19EB"
        "42F6A138C379B4D77DA3C9B62A96BDF8C420A6315B2990B5BCCED993FEDC8C92C2F7082905EB94CBA2F4A08D7ABB3135"
        "6F5789877D1242E455DA2A279A92EAD5763A90FB7C21A55DA0451DD3151BF20BE8D04D808416BA833E617E3B61A1D2B3"
        "5F534DB6D429D999A4E776B9086D7E4A30B6CAFF39CC7FC2FB9A1F8562FA0666439C95BE2B6CB4A1F170DEF13860448F"
        "2A710342AF46EBACD68702DC5CF7A46A2550C75D35C6F7C431E331D8C163354488C8968642D4E0685DE7E031422C21C2"
        "5927955EBC9DF414E28FEE483F5A9339BD1F0E61769742B2E4B58E5A62FBC429222F4205207F6DB59F0D7B2B3CA00DA0"
        "4B5024E414B2D6CC5174CF94AD6B733BCD56245F98AAE51DCCA135B1A07828F743866D527F1DB8B2E1018128A6011A77"
        "35E4D21AD7CED7F7CB757B06D7B6B78E82A68FD28061DDB70A2436784DFA308FF0781892B7E097ABC23E02633FAE2A67"
        "AFE22378B150372E60E4A1E2301DD353646DA7715BEFFD59020FD57D0E18F5D512797093B78C551801A5B2A0F821F1FC"
        "AEEA412792B81BAB0DC4796D0DA5F17F8891EC8CF4FC35210C32AF91CAF8742798A9F5B4A8E90AEA11B00AF1402713AA"
        "0D5D3BAF1C9CC04F49B281C18346BDD9F1FC60B27B99D4903FCFE2FDDAC46EB23E9021277296F778E3B2C1E8E3FD1035"
        "2751005704ED073501E0BB4AD631F1CCE22D58C811F6D375C5F8336569447A86A19C65DDC63F4D9A0D8E9A6A7FCC388E"
        "5BDBBCB3381B2860BE069936B78828D1052D7748E769D6D4DE6580B1114E6427B077C6F62691FD8697B8E113183EFAB8"
        "CD077FE5968B8E6156AB785287FA7E19B7219C4A41A64671D7E4F1795205253259748A4E166A422FED15131134E7BE31"
        "6D52CA9CFF3E8D9BE691D63B3FBD2EAEBE874DAD2F74C878B3CA0EAE852682E90CA42868EE101840BCFF80C5727AD3DF"
        "24524AB02703FAD62965B04F75F1028CC148F2AF5E48E3BF7D8D3BEF0865EC0FCF2E7C7FC0DBC1C85F15D7E259941794"
        "A4A6670A4DEABF2831F91021C1DCC40DF8596272C5E4280ACC543970A7590F756FE79BC28FCC813F42B430B4E8E27466"
        "73839CC3BB04C999413B38E255FFE3FEEA8A740BEE83E9EA7A4E9B4189742264740BD3576004B514016C7A433150478A"
        "617DF50D405F33E00A933AF734F062DB6B17C51AEB723928456A5613794CBAC78CE6A2116B33090E17FE8DFAD7EDB719"
        "AE975E5C8BB609327B773D9FDD7096B7E1177B44A65C67A33E996FC406EF19355799F35BC5BBC77C33EB6701BE1C495B"
        "A3E01DF07C734A09414C925B9C3361851961C50417692ACDB75745403365A0E88129BB027F796E8D493E33E4C993638D"
        "C6546246004DE5F2B24BC70B1317635BE4AA322DDA5FDAF1BA9B6F570F9BB295E90EF5781427EE6DAEAE2EE40243D056"
        "E3D2C0C9959102BB2650B746A1EE1B9C9763DD89D47D867F91BF543731B0ED6EFDAF41B9C06FB6F939481509DFB3518F"
        "7E6DEC9995A287B63DB4F69E95685137725021DAFCBCD1FDA74123252A02C09D919078E1B0D0226365AC518D147175F2"
        "F895D6B466BFC5D31DC7B4883866103997CCEF1DE168415589F1CAD0B0204394FEC1A715F4416B112A94EE9B233A94AE"
        "8F5E755CA4C1295E63133FFD4CEDBE0CEA941FDB9A600345BB31E93AFF45283EBBD28B26F95D947F88F550732D25FFC0"
        "4A55B3E78FAA1E9D33500AD584A06A46094863EDC5E63FC3EBE4DEC2EB292982A83242030E6B099225FDC488931B5BD6"
        "7F1E282B4C48CC8790E687D76E71A5B3C82A87D5E8C326C2F9F7B81E8CB97CBA790D0B085B3B0ED8E266039C2EB72C29"
        "926A106F54C0FDECEE9FEF88A8D8BEDB01180DF21D148CF7696B3DBFAEA398C7F5C1E43A6CD86FEEE9082DD909DB8A7E"
        "694CF472506328A69D211D80BA126B5644D62FFAEFAFEA470D92538C36F8250931853241B950B08968E93BA7A4A88355"
        "036C047C7B74B55FB103AF2109152C1325D2EFAD5DC9ED3D85DA2734C95CE39387A511A9BD52EDD900C40517EF53EDC8"
        "A8448B909875BA76BB7FF37DA55E9A96D152DA3A9BF7F09DE6D48B1633F3ACF963B17061FB356684F4A9B1CF3AB80C56"
        "45D345738D9FCE9B15A101E0607F8F24911040679BDB0C64AD22D5EEAD9526A16B5AE88A34E8914CD2F4D31E8FE7A32D"
        "DD4E38F0BED8F6BE9E00FC236A5F19570425F7832D6ECE4F3269CF848402D717BD513221B0E25BAF8BE8CB778CAEEC6E"
        "1ACCC2F0896AA84E20CC2C050284C0A628B84A6CC9C4CDE4042A4E6843EC09125E2D577892AE60C0ED643165CEA39968"
        "6923407E4D4BCABA440CC865083AA8167906D7DC441E809B00791F759519EAC28121D817513D67022FFFAD3591A61D04"
        "0557809D18C0F42BEBE6CBF71A0E227AD36D574863AA93990FB9FB88934978722A4492B2BCBD23455C7FA2E214455B0F"
        "6E7695ADE8589AA5F501203ACAD1D7F10000000000000000000000000000000000000000000000060C0F151920");
    const auto context = unhex(
        "26F6627CF049AE60F77E151A5062D07BBAF67E001D273550DBBEC99403C7CE2887CF7F66EC2B3BC8758F4941B13B72C7"
        "2CEC0719B18C34A65D4FA72C1123F041C0C655C22AFC67C210308D52CD939F83EBDBB8F4088EEFDC91A96354EE4CF802"
        "E217D450BE5EA3E4E010A8A169C64FC0A395780A26D25894171420CDE148D3B8D1F7191D54431964E5DEC7612307F1B2"
        "77459DC104C9F9FC342994D8C289C3A772CBA95B79C70640577DD31FCF8DBDABECE357A5F045847A5292E45A8471E2B9"
        "FE96EFE1B3DE95CEEA8D0788444B8F19831849A543C23E61AD");
    const auto message = unhex("43");
    check(public_key.size() == PUBLIC_KEY_BYTES && signature.size() == SIGNATURE_BYTES,
          "NIST fixture sizes changed");
    check(openssl_verify(public_key, signature, message, context), "NIST valid signature rejected");
    auto altered = signature;
    altered[0] ^= 1;
    check(!openssl_verify(public_key, altered, message, context), "Modified NIST signature accepted");
    check(!verify_signature(public_key, signature, message), "NIST signature bypassed CupidCoin context");
    // Independent hashlib computation of the scheme-bound public-key commitment.
    check(hex(key_commitment(public_key)) ==
          "9ba5bacc5dfaf46233d802d8373f7860f53a2935739bbc8938dc3807935a5b0ecc76afc6986cdd12dece25940bb3571d", "Public-key commitment disagrees with independent vector");
}
} // namespace

int main() {
    try {
        require_crypto();
        hash_tests();
        signature_tests();
        wallet_tests();
        encrypted_wallet_tests();
        encrypted_wallet_vector_tests();
        nist_vector_tests();
        std::cout << "crypto tests: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "crypto tests failed: " << error.what() << '\n';
        return 1;
    }
}
