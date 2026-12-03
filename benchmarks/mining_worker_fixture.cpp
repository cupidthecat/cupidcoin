// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"

#include <cerrno>
#include <csignal>
#include <iostream>
#include <string_view>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t wake = -1;
void request_stop(int) {
    const int saved = errno;
    const unsigned char marker = 1;
    if (wake >= 0) {
        ssize_t transferred;
        do { transferred = ::write(wake, &marker, 1); } while (transferred < 0 && errno == EINTR);
    }
    errno = saved;
}
} // namespace

int main(int argc, char** argv) {
    using namespace cupid;
    try {
        if (argc != 4) throw Error("usage: mining_worker_fixture serve|sync DIRECTORY ENDPOINT");
        const std::string_view action(argv[1]);
        if (action != "serve" && action != "sync") throw Error("unknown mining fixture command");
        constexpr std::uint64_t anchor_time = 2'000'000'002;
        const auto now = unix_time();
        if (now >= anchor_time || anchor_time - now >= 1'000'000'000)
            throw Error("wall clock is outside the synthetic fixture interval");
        ConsensusParams params;
        params.target_spacing = anchor_time - params.genesis_timestamp + 1200;
        params.no_retarget = false;
        params.asert = AsertSchedule{60, params.pow_limit_bits};
        params.max_future_seconds = 1'000'000'000;
        Hash owner;
        owner.fill(0xa5);
        const auto endpoint = PeerEndpoint::parse(argv[3]);
        if (!endpoint.is_loopback()) throw Error("mining fixture requires a loopback endpoint");
        Node node(argv[2], params);
        if (action == "serve") {
            if (node.chain().tip_header().height != 0) throw Error("mining fixture needs fresh state");
            node.mine(owner, anchor_time);
            RunOptions options;
            options.listen = {endpoint};
            options.mining_owner = owner;
            RunControl control;
            wake = control.signal_write_fd();
            if (std::signal(SIGTERM, request_stop) == SIG_ERR) throw Error("cannot install fixture stop handler");
            RunCallbacks callbacks;
            callbacks.ready = [] { std::cout << "ready" << std::endl; };
            run_peers(node, options, control, callbacks);
            wake = -1;
        } else {
            if (sync_peer(node, endpoint).stop != SyncStop::complete) throw Error("fixture sync hit a limit");
        }
        node.verify();
        std::cout << node.chain().tip_header().height << ' ' << hex(node.chain().tip()) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
