// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <openssl/err.h>
#include <openssl/evp.h>
#include <iostream>

namespace {
enum class Fault { none, setup, negative, unsupported, allocation };
Fault fault = Fault::none;
unsigned remaining = 0;
bool fired = false;
bool selected(Fault site) {
    if (fault != site || remaining == 0) return false;
    return --remaining == 0;
}
class Injection {
public:
    Injection(Fault site, unsigned ordinal = 1) {
        fault = site;
        remaining = ordinal;
        fired = false;
    }
    ~Injection() { fault = Fault::none; }
};
}

extern "C" int __real_EVP_PKEY_verify_message_init(EVP_PKEY_CTX*, EVP_SIGNATURE*, const OSSL_PARAM*);
extern "C" int __wrap_EVP_PKEY_verify_message_init(EVP_PKEY_CTX* ctx, EVP_SIGNATURE* algorithm,
                                                  const OSSL_PARAM* parameters) {
    if (selected(Fault::setup)) {
        fired = true;
        return 0;
    }
    return __real_EVP_PKEY_verify_message_init(ctx, algorithm, parameters);
}

#ifdef CUPID_TEST_PROVIDER_MALLOC
namespace {
bool fail_workspace = false;
int allocation_result = 1;
bool allocator_error_observed = false;
}
extern "C" void* __real_malloc(std::size_t);
extern "C" void* __wrap_malloc(std::size_t bytes) {
    if (fail_workspace && bytes >= 32 * 1024) {
        fail_workspace = false;
        fired = true;
        return nullptr;
    }
    return __real_malloc(bytes);
}
#endif

extern "C" int __real_EVP_PKEY_verify(EVP_PKEY_CTX*, const unsigned char*, std::size_t,
                                     const unsigned char*, std::size_t);
extern "C" int __wrap_EVP_PKEY_verify(EVP_PKEY_CTX* ctx, const unsigned char* signature,
                                     std::size_t sig_size, const unsigned char* data, std::size_t size) {
    if (selected(Fault::negative) || selected(Fault::unsupported)) {
        fired = true;
        return fault == Fault::unsupported ? -2 : -1;
    }
#ifdef CUPID_TEST_PROVIDER_MALLOC
    const bool check_allocation = selected(Fault::allocation);
    fail_workspace = check_allocation;
#endif
    const int result = __real_EVP_PKEY_verify(ctx, signature, sig_size, data, size);
#ifdef CUPID_TEST_PROVIDER_MALLOC
    fail_workspace = false;
    if (check_allocation) {
        allocation_result = result;
        allocator_error_observed = ERR_GET_REASON(ERR_peek_error()) == ERR_R_MALLOC_FAILURE;
    }
#endif
    return result;
}

namespace {
using namespace branch_test;

void verification(const KeyPair& key) {
    const Bytes message{1, 2, 3};
    const auto pub = key.public_key();
    const auto signature = key.sign(message);
    auto invalid = signature;
    invalid[0] ^= 1;
    ERR_raise(ERR_LIB_CRYPTO, ERR_R_MALLOC_FAILURE);
    require(!verify_signature(pub, invalid, message) && !ERR_peek_error(),
            "an earlier fatal error cannot change a genuine signature mismatch");
    constexpr Fault faults[] = {
        Fault::negative, Fault::unsupported,
#ifdef CUPID_TEST_PROVIDER_MALLOC
        Fault::allocation,
#endif
    };
    for (const auto site : faults) {
        Injection failure(site);
        rejects("verification operation failed", [&] { (void)verify_signature(pub, signature, message); },
                "verification operation failed");
        require(fired && !ERR_peek_error(), "failure reached verification and consumed its error queue");
#ifdef CUPID_TEST_PROVIDER_MALLOC
        if (site == Fault::allocation)
            require(allocation_result == 0 && allocator_error_observed,
                    "pinned provider returned zero and queued its allocation error");
#endif
    }
    require(verify_signature(pub, signature, message), "valid signature succeeds on retry");
}

void pending_payments(const std::filesystem::path& directory, const KeyPair& key) {
    const auto file = directory / "mempool.dat";
    std::array<Transaction, 2> payments;
    Bytes saved;
    {
        Node node(directory, params);
        for (std::size_t i = 0; i < payments.size(); ++i) {
            const auto block = node.mine(key.owner(), now + i);
            const auto& reward = block.transactions.front();
            payments[i] = spend(point(reward), coin(reward, block.header.height), key, key.owner(), 100 + i);
        }
        for (const auto& tx : payments) node.submit(tx);
        const auto tip = node.chain().tip();
        const auto next = candidate(node.chain().tip_header(), key.owner(), 17);
        saved = read_file(file, MAX_MEMPOOL_BYTES);
        {
            Injection failure(Fault::negative, 2);
            rejects("live reconsideration propagates a provider failure",
                    [&] { node.accept_block(next, now + 100); }, "verification operation failed");
            require(fired, "second pending verification failed during the proposed extension");
        }
        pending_is(node.pending(), {transaction_id(payments[0]), transaction_id(payments[1])});
        require(node.chain().tip() == tip && !node.chain().contains(id(next)) && Database(directory).tip() == tip &&
                read_file(file, MAX_MEMPOOL_BYTES) == saved, "failure preserves the live tip, durable tip and file");
        require(node.accept_block(next, now + 100).tip_changed, "same node accepts the extension on retry");
    }
    constexpr Fault faults[] = {
        Fault::setup, Fault::unsupported,
#ifdef CUPID_TEST_PROVIDER_MALLOC
        Fault::allocation,
#endif
    };
    for (const auto site : faults) {
        Injection failure(site, 2);
        rejects("late startup provider failure", [&] { Node node(directory, params, ChainstateMode::normal,
                                                                 {1, MAX_MEMPOOL_BYTES}); },
                site == Fault::setup ? "initialize ML-DSA-65 verification" : "verification operation failed");
        require(fired && read_file(file, MAX_MEMPOOL_BYTES) == saved, "recovery preserves both original records");
    }
    // A real signature mismatch is a transaction rejection during the same restart path.
    auto damaged = saved;
    damaged[damaged.size() - SIGNATURE_BYTES] ^= 1;
    write_file_atomic(file, damaged);
    {
        Node node(directory, params);
        pending_is(node.pending(), {transaction_id(payments[0])});
    }
    write_file_atomic(file, saved);
    Node repaired(directory, params);
    pending_is(repaired.pending(), {transaction_id(payments[0]), transaction_id(payments[1])});
}
}

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto key = KeyPair::generate();
        verification(key);
        pending_payments(temporary.path, key);
        std::cout << "provider failure: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
