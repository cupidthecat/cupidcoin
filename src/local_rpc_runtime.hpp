// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/local_rpc.hpp"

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
    explicit LocalRpcRuntime(const std::filesystem::path& directory,
                             std::optional<Hash> mining_owner = std::nullopt);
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
