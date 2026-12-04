// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "../src/local_rpc_runtime.hpp"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <new>
#include <poll.h>
#include <thread>

namespace collection_allocation_fault {
thread_local unsigned refused = 0;
void* allocate(std::size_t size) {
    if (allocation_fault::enabled && allocation_fault::remaining == 0) ++refused;
    return allocation_fault::allocate(size);
}
}
void* operator new(std::size_t size) { return collection_allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return collection_allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return collection_allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return collection_allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }

namespace {
using namespace branch_test;
using namespace std::chrono_literals;
std::atomic<int> delay_ms{0};
std::atomic<unsigned> delayed_collections{0};
bool fail_collection_allocation = false;
unsigned marks_before_failure = 0;
sqlite3* failed_owner = nullptr;

int trace(unsigned event, void* context, void* statement, void*) noexcept {
    if (event != SQLITE_TRACE_PROFILE || !fail_collection_allocation) return 0;
    const auto* text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
    if (!text || !std::string_view(text).starts_with("INSERT INTO temp.owner_gc_marks")) return 0;
    if (++marks_before_failure == 3) {
        fail_collection_allocation = false;
        failed_owner = static_cast<sqlite3*>(context);
        // Only the serialized owner thread refuses allocations. The client
        // can still receive the connection close and report its transport error.
        allocation_fault::enabled = true;
        allocation_fault::remaining = 0;
    }
    return 0;
}

int authorize(void*, int action, const char* first, const char*, const char*, const char*) noexcept {
    if (action == SQLITE_CREATE_TEMP_TABLE && first && std::string_view(first) == "owner_gc_marks") {
        const auto delay = delay_ms.exchange(0);
        if (delay > 0) {
            ++delayed_collections;
            // Delay actual maintenance after request framing has completed.
            std::this_thread::sleep_for(std::chrono::milliseconds{delay});
        }
    }
    return SQLITE_OK;
}

int install(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
    const auto result = sqlite3_set_authorizer(db, authorize, nullptr);
    return result == SQLITE_OK ? sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, trace, db) : result;
}

class Extension {
public:
    Extension() {
        require(sqlite3_auto_extension(reinterpret_cast<void (*)()>(install)) == SQLITE_OK,
                "registered reached collection delay");
    }
    ~Extension() { sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(install)); }
};

template<class Result>
Result finish(LocalRpcRuntime& runtime, Node& node, std::future<Result>& request) {
    const auto deadline = std::chrono::steady_clock::now() + 12s;
    while (request.wait_for(0ms) != std::future_status::ready) {
        if (std::chrono::steady_clock::now() >= deadline) throw Error("collection fixture exceeded its deadline");
        pollfd descriptor{runtime.fd(), runtime.events(), 0};
        const auto result = ::poll(&descriptor, 1, 10);
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) throw Error("collection fixture poll failed");
        // A reached SQL hook may arm refusal during this call. Keep it active
        // through rollback, peer cleanup and the final node health check.
        const allocation_fault::Scope restore_allocations;
        runtime.service(node, result == 0 ? 0 : descriptor.revents);
    }
    return request.get();
}

void exercise(const std::filesystem::path& directory) {
    const Extension extension;
    prepare_local_rpc_directory(directory);
    { Node activate(directory, params, ChainstateMode::persistent_branches); }
    Node node(directory, params, ChainstateMode::indexed_metadata, {}, [] { return now; }, std::nullopt, true);
    Hash owner{};
    owner[0] = 0x42;
    for (unsigned i = 0; i != 8; ++i)
        require(node.accept_block(candidate(node.chain().tip_header(), owner, i + 1), now).tip_changed,
                "prepared live obsolete index paths");
    const auto tip = node.chain().tip();
    const LocalRpcClient client(directory, 100ms);
    rejects("zero collection deadline", [&] { client.collect_private_indexes(0ms); }, "timeout");
    rejects("unbounded collection deadline", [&] {
        client.collect_private_indexes(LOCAL_RPC_COLLECTION_TIMEOUT + 1ms);
    }, "timeout");

    {
        LocalRpcRuntime runtime(directory, true, std::nullopt);
        delay_ms = static_cast<int>(LOCAL_RPC_TIMEOUT.count()) + 200;
        auto request = std::async(std::launch::async, [&] { return client.collect_private_indexes(10s); });
        const auto report = finish(runtime, node, request);
        require(delayed_collections == 1 && delay_ms == 0,
                "collection crossed the normal request deadline inside its private transaction");
        require(report.owner && report.metadata && report.owner->nodes_removed != 0 &&
                    report.metadata->nodes_removed != 0,
                "fresh reply deadline acknowledges both completed private collections");
        require(node.chain().tip() == tip, "slow maintenance leaves the selected chain unchanged");

        const auto next = candidate(node.chain().tip_header(), owner, 90);
        require(node.accept_block(next, now).tip_changed, "node continues after slow acknowledged collection");
        delay_ms = 200;
        auto expired = std::async(std::launch::async, [&] { return client.collect_private_indexes(50ms); });
        rejects("client deadline does not wait indefinitely", [&] {
            (void)finish(runtime, node, expired);
        }, "deadline");
        require(delayed_collections == 2 && delay_ms == 0,
                "short client deadline expires while real collection continues");
        // Flush or discard the bounded reply to the departed peer.
        runtime.service(node, POLLOUT);
        const auto repeated = node.collect_private_indexes();
        require(repeated.owner && repeated.metadata && repeated.owner->nodes_removed == 0 &&
                    repeated.metadata->nodes_removed == 0,
                "transport timeout did not undo completed private maintenance");
        require(node.chain().tip() == id(next), "unacknowledged maintenance preserves node usability");

        const auto allocation_block = candidate(node.chain().tip_header(), owner, 91);
        require(node.accept_block(allocation_block, now).tip_changed,
                "prepared obsolete paths for the reached allocation failure");
        const auto allocation_tip = node.chain().tip();
        const LocalRpcClient recovery_client(directory, 1s);
        fail_collection_allocation = true;
        auto failed = std::async(std::launch::async, [&] {
            return recovery_client.collect_private_indexes(1s);
        });
        rejects("clean collection allocation failure closes only its peer", [&] {
            (void)finish(runtime, node, failed);
        }, "truncated frame");
        require(!fail_collection_allocation && marks_before_failure == 3 && failed_owner &&
                    collection_allocation_fault::refused != 0,
                "operation 18 reached the owner node allocation after three successful marks");
        require(sqlite3_get_autocommit(failed_owner) != 0 &&
                    sqlite3_txn_state(failed_owner, nullptr) == SQLITE_TXN_NONE,
                "clean allocation failure ended the private main and temporary transactions");
        require(node.chain().tip() == allocation_tip, "failed maintenance preserves the selected tip");
        auto information = std::async(std::launch::async, [&] { return recovery_client.info(); });
        require(finish(runtime, node, information).tip == allocation_tip,
                "the same runtime serves a new authenticated request after allocation recovery");
        auto retry = std::async(std::launch::async, [&] {
            return recovery_client.collect_private_indexes(1s);
        });
        const auto recovered = finish(runtime, node, retry);
        require(recovered.owner && recovered.metadata && recovered.owner->nodes_removed != 0 &&
                    recovered.metadata->nodes_removed != 0,
                "a subsequent RPC collection completes both private commits");
        require(node.chain().tip() == allocation_tip, "retried maintenance preserves the selected tip");
    }
    {
        LocalRpcRuntime mining_only(directory, false, owner);
        auto request = std::async(std::launch::async, [&] { return client.collect_private_indexes(1s); });
        rejects("mining-only sockets do not expose index maintenance", [&] {
            (void)finish(mining_only, node, request);
        }, "rejected");
        require(delayed_collections == 2, "disabled operation does not reach collection");
    }
    node.verify();
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        exercise(temporary.path / "node");
        std::cout << "local RPC collection: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
