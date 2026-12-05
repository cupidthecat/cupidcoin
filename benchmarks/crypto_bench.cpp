// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/crypto.hpp"

#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/provider.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <memory>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/utsname.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<unsigned char>;
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using KeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using Signature = std::unique_ptr<EVP_SIGNATURE, decltype(&EVP_SIGNATURE_free)>;
using Library = std::unique_ptr<OSSL_LIB_CTX, decltype(&OSSL_LIB_CTX_free)>;
using Provider = std::unique_ptr<OSSL_PROVIDER, decltype(&OSSL_PROVIDER_unload)>;
constexpr char PROPERTY_QUERY[] = "provider=default";

struct Options {
    std::size_t samples = 100;
    std::size_t slow_samples = 5;
    std::size_t warmup = 3;
    std::size_t message_bytes = 1024;
    bool include_slh = true;
    bool compare_slh_category_3 = false;
    std::string source_revision = "unspecified";
    std::string source_sha256 = "unspecified";
};

struct Algorithm {
    const char* name;
    std::size_t public_bytes;
    std::size_t signature_bytes;
    bool slow;
    bool category_3_comparison_only = false;
};

constexpr std::array ALGORITHMS{
    Algorithm{"ML-DSA-65", 1952, 3309, false},
    Algorithm{"ML-DSA-87", 2592, 4627, false},
    Algorithm{"SLH-DSA-SHAKE-192s", 48, 16224, true},
    Algorithm{"SLH-DSA-SHA2-192s", 48, 16224, true, true},
    Algorithm{"SLH-DSA-SHAKE-192f", 48, 35664, true, true},
    Algorithm{"SLH-DSA-SHA2-192f", 48, 35664, true, true},
};

struct Measurements {
    Algorithm algorithm;
    std::vector<double> keygen;
    std::vector<double> signing;
    std::vector<double> verification;
};

[[noreturn]] void failure(const std::string& operation) {
    const auto code = ERR_get_error();
    std::array<char, 256> detail{};
    if (code != 0) ERR_error_string_n(code, detail.data(), detail.size());
    ERR_clear_error();
    throw std::runtime_error(operation + (code == 0 ? "" : ": " + std::string(detail.data())));
}

std::size_t count(std::string_view text, std::size_t minimum, std::size_t maximum) {
    std::size_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value < minimum || value > maximum) {
        throw std::runtime_error("Invalid benchmark count: " + std::string(text));
    }
    return value;
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--skip-slh") {
            options.include_slh = false;
            continue;
        }
        if (option == "--compare-slh-category-3") {
            options.compare_slh_category_3 = true;
            continue;
        }
        if (++i == argc) throw std::runtime_error("Missing value for " + std::string(option));
        const std::string_view value(argv[i]);
        if (option == "--samples") options.samples = count(value, 1, 10000);
        else if (option == "--slow-samples") options.slow_samples = count(value, 1, 1000);
        else if (option == "--warmup") options.warmup = count(value, 0, 1000);
        else if (option == "--message-bytes") options.message_bytes = count(value, 1, 1048576);
        else if (option == "--source-revision") options.source_revision = value;
        else if (option == "--source-sha256") options.source_sha256 = value;
        else throw std::runtime_error("Unknown benchmark option: " + std::string(option));
    }
    if (options.compare_slh_category_3 && !options.include_slh)
        throw std::runtime_error("--compare-slh-category-3 cannot be combined with --skip-slh");
    return options;
}

std::string json_string(std::string_view value) {
    std::ostringstream output;
    output << '"';
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == '"' || byte == '\\') output << '\\' << character;
        else if (byte < 0x20) {
            output << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                   << static_cast<unsigned int>(byte) << std::dec;
        } else output << character;
    }
    output << '"';
    return output.str();
}

std::string utc_time() {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    const auto* utc = std::gmtime(&now);
    if (utc == nullptr) throw std::runtime_error("Cannot determine benchmark timestamp");
    std::ostringstream output;
    output << std::put_time(utc, "%Y-%m-%dT%H:%M:%SZ");
    return output.str();
}

std::string cpu_model() {
#ifdef __linux__
    std::ifstream input("/proc/cpuinfo");
    std::string line;
    while (std::getline(input, line)) {
        if (!line.starts_with("model name")) continue;
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const auto first = line.find_first_not_of(" \t", colon + 1);
        if (first != std::string::npos) return line.substr(first);
    }
#endif
    return "not captured";
}

std::string operating_system() {
#ifdef __linux__
    struct utsname info{};
    if (::uname(&info) == 0) {
        return std::string(info.sysname) + " " + info.release + " " + info.machine;
    }
#endif
    return "not captured";
}

std::string compiler() {
#if defined(__clang__)
    return std::string("Clang ") + __clang_version__;
#elif defined(__GNUC__)
    return std::string("GCC ") + __VERSION__;
#else
    return "not captured";
#endif
}

KeyContext operation_context(OSSL_LIB_CTX* library, EVP_PKEY* key,
                             EVP_SIGNATURE* signature, bool sign,
                             std::string_view context = cupid::SIGNING_CONTEXT) {
    KeyContext operation(EVP_PKEY_CTX_new_from_pkey(library, key, PROPERTY_QUERY),
                         EVP_PKEY_CTX_free);
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
                                          const_cast<char*>(context.data()), context.size()),
        OSSL_PARAM_construct_end(),
    };
    if (!operation) failure("Cannot allocate signature context");
    const auto initialized = sign ?
        EVP_PKEY_sign_message_init(operation.get(), signature, parameters) :
        EVP_PKEY_verify_message_init(operation.get(), signature, parameters);
    if (initialized != 1) failure("Cannot initialize pure-message signature operation");
    return operation;
}

/** Import a public-only key so verification cannot use private-key state. */
Key import_public(OSSL_LIB_CTX* library, const Algorithm& algorithm, EVP_PKEY* key) {
    Bytes bytes(algorithm.public_bytes);
    std::size_t written = 0;
    if (EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY,
                                        bytes.data(), bytes.size(), &written) != 1 ||
        written != algorithm.public_bytes) {
        failure("Unexpected public-key size for " + std::string(algorithm.name));
    }
    KeyContext import(EVP_PKEY_CTX_new_from_name(library, algorithm.name, PROPERTY_QUERY),
                      EVP_PKEY_CTX_free);
    if (!import || EVP_PKEY_fromdata_init(import.get()) != 1) failure("Cannot import public key");
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, bytes.data(), bytes.size()),
        OSSL_PARAM_construct_end(),
    };
    EVP_PKEY* raw = nullptr;
    const auto result = EVP_PKEY_fromdata(import.get(), &raw, EVP_PKEY_PUBLIC_KEY, parameters);
    Key public_key(raw, EVP_PKEY_free);
    if (result != 1 || !public_key) failure("Public-key import failed");
    return public_key;
}

void reject_corruption(OSSL_LIB_CTX* library, EVP_PKEY* public_key,
                       EVP_SIGNATURE* algorithm, const Bytes& signature,
                       const Bytes& message) {
    auto changed = message;
    changed.front() ^= 1;
    auto context = operation_context(library, public_key, algorithm, false);
    if (EVP_PKEY_verify(context.get(), signature.data(), signature.size(),
                        changed.data(), changed.size()) != 0) {
        failure("Modified message was not rejected");
    }
    ERR_clear_error();
    auto changed_signature = signature;
    changed_signature.front() ^= 1;
    context = operation_context(library, public_key, algorithm, false);
    if (EVP_PKEY_verify(context.get(), changed_signature.data(), changed_signature.size(),
                        message.data(), message.size()) != 0) {
        failure("Modified signature was not rejected");
    }
    ERR_clear_error();
    context = operation_context(library, public_key, algorithm, false, "CupidCoin/benchmark/wrong");
    if (EVP_PKEY_verify(context.get(), signature.data(), signature.size(),
                        message.data(), message.size()) != 0) {
        failure("Wrong signature context was not rejected");
    }
    ERR_clear_error();
}

/**
 * Measure one successful EVP operation per sample. Context creation, key
 * import, buffer allocation, validation, and cleanup occur outside the timers.
 * Each round uses a fresh random key; every measured signature is verified.
 */
Measurements measure(OSSL_LIB_CTX* library, const Algorithm& algorithm, const Options& options) {
    Measurements result{algorithm, {}, {}, {}};
    const auto samples = algorithm.slow ? options.slow_samples : options.samples;
    result.keygen.reserve(samples);
    result.signing.reserve(samples);
    result.verification.reserve(samples);
    Signature signature_algorithm(EVP_SIGNATURE_fetch(library, algorithm.name, PROPERTY_QUERY),
                                  EVP_SIGNATURE_free);
    if (!signature_algorithm) failure("Signature algorithm unavailable: " + std::string(algorithm.name));
    Bytes message(options.message_bytes);
    for (std::size_t i = 0; i < message.size(); ++i) {
        message[i] = static_cast<unsigned char>(i % 251);
    }
    for (std::size_t round = 0; round < options.warmup + samples; ++round) {
        KeyContext generation(EVP_PKEY_CTX_new_from_name(library, algorithm.name, PROPERTY_QUERY),
                              EVP_PKEY_CTX_free);
        if (!generation || EVP_PKEY_keygen_init(generation.get()) != 1) failure("Cannot initialize key generation");
        EVP_PKEY* raw = nullptr;
        const auto key_start = Clock::now();
        const auto generated = EVP_PKEY_generate(generation.get(), &raw);
        const auto key_end = Clock::now();
        Key key(raw, EVP_PKEY_free);
        if (generated != 1 || !key) failure("Key generation failed");
        if (EVP_PKEY_get_size(key.get()) != static_cast<int>(algorithm.signature_bytes)) {
            failure("Unexpected signature capacity for " + std::string(algorithm.name));
        }
        auto public_key = import_public(library, algorithm, key.get());
        auto signing = operation_context(library, key.get(), signature_algorithm.get(), true);
        Bytes signature(algorithm.signature_bytes);
        std::size_t size = signature.size();
        const auto sign_start = Clock::now();
        const auto signed_ok = EVP_PKEY_sign(signing.get(), signature.data(), &size,
                                             message.data(), message.size());
        const auto sign_end = Clock::now();
        if (signed_ok != 1 || size != algorithm.signature_bytes) failure("Signature generation failed");
        auto verification = operation_context(library, public_key.get(), signature_algorithm.get(), false);
        const auto verify_start = Clock::now();
        const auto verified = EVP_PKEY_verify(verification.get(), signature.data(), signature.size(),
                                               message.data(), message.size());
        const auto verify_end = Clock::now();
        if (verified != 1) failure("Generated signature did not verify");
        if (round == 0) {
            reject_corruption(library, public_key.get(), signature_algorithm.get(), signature, message);
        }
        if (round >= options.warmup) {
            result.keygen.push_back(std::chrono::duration<double, std::micro>(key_end - key_start).count());
            result.signing.push_back(std::chrono::duration<double, std::micro>(sign_end - sign_start).count());
            result.verification.push_back(
                std::chrono::duration<double, std::micro>(verify_end - verify_start).count());
        }
    }
    return result;
}

void print_samples(std::ostream& output, const std::vector<double>& values) {
    auto sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const auto size = sorted.size();
    const auto median = size % 2 == 0 ?
        (sorted[size / 2 - 1] + sorted[size / 2]) / 2.0 : sorted[size / 2];
    const auto p95 = sorted[(95 * size + 99) / 100 - 1];
    const auto mean = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(size);
    output << "{\"median\":" << median << ",\"p95\":" << p95
           << ",\"minimum\":" << sorted.front() << ",\"maximum\":" << sorted.back()
           << ",\"mean\":" << mean << ",\"samples\":[";
    for (std::size_t i = 0; i < size; ++i) {
        if (i != 0) output << ',';
        output << values[i];
    }
    output << "]}";
}

void print_result(const Options& options, const std::string& started,
                  const std::vector<Measurements>& measurements) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(3);
    output << "{\n  \"schema\":1,\n  \"started_utc\":" << json_string(started)
           << ",\n  \"source_revision\":" << json_string(options.source_revision)
           << ",\n  \"benchmark_source_sha256\":" << json_string(options.source_sha256)
           << ",\n  \"compiler\":" << json_string(compiler())
           << ",\n  \"openssl\":" << json_string(OpenSSL_version(OPENSSL_VERSION))
           << ",\n  \"provider\":\"default\""
           << ",\n  \"cpu_model\":" << json_string(cpu_model())
           << ",\n  \"visible_hardware_threads\":" << std::thread::hardware_concurrency()
           << ",\n  \"operating_system\":" << json_string(operating_system())
           << ",\n  \"message_bytes\":" << options.message_bytes
           << ",\n  \"signing_context\":" << json_string(cupid::SIGNING_CONTEXT)
           << ",\n  \"warmup_rounds_per_algorithm\":" << options.warmup
           << ",\n  \"units\":\"microseconds\""
           << ",\n  \"timing_scope\":\"single EVP operation; setup, allocation, import, checks and cleanup excluded\""
           << ",\n  \"algorithms\":[\n";
    for (std::size_t i = 0; i < measurements.size(); ++i) {
        const auto& measured = measurements[i];
        if (i != 0) output << ",\n";
        output << "    {\"name\":" << json_string(measured.algorithm.name)
               << ",\"public_key_bytes\":" << measured.algorithm.public_bytes
               << ",\"signature_bytes\":" << measured.algorithm.signature_bytes
               << ",\"sample_count\":" << measured.keygen.size() << ",\"keygen\":";
        print_samples(output, measured.keygen);
        output << ",\"sign\":";
        print_samples(output, measured.signing);
        output << ",\"verify\":";
        print_samples(output, measured.verification);
        output << '}';
    }
    output << "\n  ]\n}\n";
    std::cout << output.str();
    if (!std::cout) throw std::runtime_error("Cannot write benchmark results");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            std::cout << "Usage: crypto_bench [--samples N] [--slow-samples N] [--warmup N]\n"
                         "                    [--message-bytes N] [--skip-slh]\n"
                         "                    [--compare-slh-category-3]\n"
                         "                    [--source-revision REV] [--source-sha256 HASH]\n"
                         "Print JSON timing samples. Defaults: 100 ML-DSA rounds, 5 SHAKE-192s rounds,\n"
                         "3 warmup rounds per algorithm, and a 1024-byte synthetic message.\n"
                         "Use --compare-slh-category-3 to include all four FIPS 205 category-3 sets.\n";
            return 0;
        }
        const auto options = parse_options(argc, argv);
        if (OpenSSL_version_num() < 0x30500000L) failure("OpenSSL 3.5 or newer is required");
        Library library(OSSL_LIB_CTX_new(), OSSL_LIB_CTX_free);
        if (!library) failure("Cannot allocate OpenSSL library context");
        Provider provider(OSSL_PROVIDER_load(library.get(), "default"), OSSL_PROVIDER_unload);
        if (!provider) failure("Cannot load the OpenSSL default provider");
        const auto started = utc_time();
        std::vector<Measurements> measurements;
        for (const auto& algorithm : ALGORITHMS) {
            if (algorithm.slow && !options.include_slh) continue;
            if (algorithm.category_3_comparison_only && !options.compare_slh_category_3) continue;
            std::cerr << "Benchmarking " << algorithm.name << '\n';
            measurements.push_back(measure(library.get(), algorithm, options));
        }
        print_result(options, started, measurements);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "crypto_bench: " << error.what() << '\n';
        return 1;
    }
}
