// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/local_rpc.hpp"
#include <functional>

namespace cupid {
/** Create/check a private node directory before opening Node for an RPC-enabled
 * CLI run. Reject occupied RPC names. Socket publication checks again. */
std::filesystem::path prepare_local_rpc_directory(const std::filesystem::path& directory);

/** One nonblocking local RPC connection on the sole peer-runtime Node owner.
 * No socket waits inside service; no background Node access. Poll the current
 * fd/events until deadline, then call service once per owner round.
 */
class LocalRpcRuntime {
public:
    LocalRpcRuntime(const std::filesystem::path& directory, bool wallet_enabled,
                    std::optional<Hash> mining_owner,
                    std::function<std::uint64_t()> mining_clock = unix_time);
    ~LocalRpcRuntime();
    LocalRpcRuntime(const LocalRpcRuntime&) = delete;
    LocalRpcRuntime& operator=(const LocalRpcRuntime&) = delete;
    int fd() const;
    short events() const;
    std::chrono::steady_clock::time_point deadline() const;
    void service(Node& node, short events);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid
