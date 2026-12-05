// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "mining_work_cli.hpp"
#include "mining_ranges.hpp"
#include "cupid/consensus.hpp"
#include "cupid/local_rpc.hpp"
#include "cupid/storage.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <limits>

namespace cupid {
namespace {
constexpr std::string_view work_magic = "CUPWRK01";
constexpr std::string_view proof_magic = "CUPPRF01";
constexpr std::string_view template_magic = "CUPTPL01";
constexpr std::size_t work_size = 8 + Hash{}.size() + BLOCK_HEADER_BYTES;
constexpr std::size_t proof_size = 8 + 2 * Hash{}.size() + sizeof(std::uint64_t);
constexpr std::size_t template_prefix_size = 8 + Hash{}.size();
constexpr std::uint64_t max_attempts = 10'000'000;

struct MiningWork {
    Hash genesis;
    BlockHeader header;
};

std::uint64_t integer(std::string_view value) {
    std::uint64_t result{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
        throw Error("expected an unsigned decimal integer");
    return result;
}

Hash read_hash(std::span<const Byte> data, std::size_t offset) {
    Hash hash{};
    std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(offset), hash.size(), hash.begin());
    return hash;
}

void check_frame(const Bytes& bytes, std::size_t size, std::string_view magic) {
    if (bytes.size() != size || !std::equal(magic.begin(), magic.end(), bytes.begin()))
        throw Error("invalid mining work or proof file");
}

void check_header(const BlockHeader& header, const ConsensusParams& params) {
    if (header.version != 1 || header.network != params.network || header.nonce != 0 ||
        header.height == 0 || is_zero(header.previous) ||
        target_from_bits(header.bits) > target_from_bits(params.pow_limit_bits))
        throw Error("invalid mining job for the selected profile");
}

MiningWork read_work(const std::filesystem::path& path, const ConsensusParams& params,
                     const Hash& genesis) {
    const auto bytes = read_file(path, work_size);
    check_frame(bytes, work_size, work_magic);
    if (read_hash(bytes, 8) != genesis) throw Error("mining work genesis mismatch");
    const auto header = decode_header(std::span<const Byte>(bytes).subspan(8 + genesis.size()));
    check_header(header, params);
    return {genesis, header};
}

void check_review(const MiningWork& work, std::string_view expected_job, std::string_view expected_parent) {
    if (block_id(work.header) != hash_from_hex(std::string(expected_job)) ||
        work.header.previous != hash_from_hex(std::string(expected_parent)))
        throw Error("mining job or parent differs from reviewed identity");
}

void check_template(const Block& block, const ConsensusParams& params) {
    check_header(block.header, params);
    if (block.transactions.empty() || merkle_root(block.transactions) != block.header.merkle)
        throw Error("mining template transaction commitment mismatch");
    const auto& reward = block.transactions.front();
    if (!reward.coinbase || reward.coinbase_height != block.header.height || !reward.inputs.empty() ||
        reward.lock_height != 0 || reward.outputs.size() > 1)
        throw Error("invalid mining template coinbase");
    if (!reward.outputs.empty()) {
        const auto& payout = reward.outputs.front();
        if (payout.amount == 0 || payout.amount > MAX_MONEY || payout.scheme != ML_DSA_65 || is_zero(payout.owner))
            throw Error("invalid mining template payout");
    }
    std::size_t signatures = 0;
    for (std::size_t i = 0; i < block.transactions.size(); ++i) {
        const auto& tx = block.transactions[i];
        if (tx.network != params.network || tx.coinbase != (i == 0) ||
            tx.inputs.size() > MAX_BLOCK_SIGNATURES - signatures)
            throw Error("invalid mining template transaction network, kind or signature count");
        signatures += tx.inputs.size();
    }
}

Bytes encode_template(const Block& block, const Hash& genesis) {
    auto body = encode_block(block);
    Bytes bytes(template_prefix_size);
    auto end = std::copy(template_magic.begin(), template_magic.end(), bytes.begin());
    std::copy(genesis.begin(), genesis.end(), end);
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}

Block read_template(const std::filesystem::path& path, const ConsensusParams& params, const Hash& genesis) {
    const auto bytes = read_file(path, template_prefix_size + MAX_BLOCK_BYTES);
    if (bytes.size() < template_prefix_size + BLOCK_HEADER_BYTES ||
        !std::equal(template_magic.begin(), template_magic.end(), bytes.begin()) || read_hash(bytes, 8) != genesis)
        throw Error("invalid mining template file or genesis mismatch");
    auto block = decode_block(std::span<const Byte>(bytes).subspan(template_prefix_size));
    check_template(block, params);
    return block;
}

Bytes encode_work(const MiningWork& work) {
    Bytes bytes(work_size);
    auto end = std::copy(work_magic.begin(), work_magic.end(), bytes.begin());
    end = std::copy(work.genesis.begin(), work.genesis.end(), end);
    const auto header = encode_header(work.header);
    if (header.size() != BLOCK_HEADER_BYTES) throw Error("unexpected canonical header size");
    std::copy(header.begin(), header.end(), end);
    return bytes;
}

Bytes encode_proof(const MiningWork& work, std::uint64_t nonce) {
    Bytes bytes(proof_size);
    auto end = std::copy(proof_magic.begin(), proof_magic.end(), bytes.begin());
    end = std::copy(work.genesis.begin(), work.genesis.end(), end);
    const auto job = block_id(work.header);
    end = std::copy(job.begin(), job.end(), end);
    for (unsigned i = 0; i < 8; ++i) *end++ = static_cast<Byte>(nonce >> (8 * i));
    return bytes;
}

BlockHeader read_proof(const std::filesystem::path& path, const MiningWork& work,
                       const ConsensusParams& params) {
    const auto bytes = read_file(path, proof_size);
    check_frame(bytes, proof_size, proof_magic);
    if (read_hash(bytes, 8) != work.genesis ||
        read_hash(bytes, 8 + work.genesis.size()) != block_id(work.header))
        throw Error("mining proof belongs to different work");
    auto solved = work.header;
    for (unsigned i = 0; i < 8; ++i)
        solved.nonce |= static_cast<std::uint64_t>(bytes[proof_size - 8 + i]) << (8 * i);
    if (!valid_proof(solved, params)) throw Error("mining proof does not meet target");
    return solved;
}

void print_work_fields(std::ostream& out, const MiningWork& work) {
    const auto& h = work.header;
    out << "{\"genesis\":\"" << hex(work.genesis) << "\",\"job\":\"" << hex(block_id(h))
        << "\",\"parent\":\"" << hex(h.previous) << "\",\"merkle\":\"" << hex(h.merkle)
        << "\",\"height\":" << h.height << ",\"timestamp\":" << h.timestamp
        << ",\"target\":\"" << hex(target_from_bits(h.bits))
        << "\",\"header\":\"" << hex(encode_header(h)) << '"';
}

void print_work(std::ostream& out, const MiningWork& work) {
    print_work_fields(out, work);
    out << "}\n";
}

void print_solution(std::ostream& out, const MiningWork& work, const BlockHeader& solved) {
    out << "{\"job\":\"" << hex(block_id(work.header)) << "\",\"block\":\"" << hex(block_id(solved))
        << "\",\"height\":" << solved.height << ",\"nonce\":\"" << solved.nonce << "\"}\n";
}

void print_template(std::ostream& out, const Block& block, const Hash& genesis) {
    print_work_fields(out, {genesis, block.header});
    const auto& outputs = block.transactions.front().outputs;
    out << ",\"reward_address\":";
    if (outputs.empty()) out << "null";
    else out << '"' << address(outputs.front().owner, block.header.network, AddressFormat::bech32m) << '"';
    out << ",\"reward_atoms\":" << (outputs.empty() ? 0 : outputs.front().amount)
        << ",\"transactions\":[";
    bool first = true;
    for (const auto& tx : block.transactions) {
        if (!first) out << ',';
        first = false;
        out << "{\"txid\":\"" << hex(transaction_id(tx)) << "\",\"wtxid\":\"" << hex(witness_id(tx)) << "\"}";
    }
    out << "]}\n";
}
} // namespace

void run_mining_work(const std::filesystem::path& directory, const ConsensusParams& params,
                     std::span<const std::string_view> args, std::ostream& output) {
    if (args.empty()) throw Error("mining-work needs an operation; use --help");
    const auto profile = test_network_params(test_network_name(params.network));
    if (!profile || *profile != params) throw Error("mining work requires a fixed test profile");
    const auto genesis = block_id(genesis_block(params).header);
    if (args[0] == "fetch" && args.size() == 2) {
        const LocalRpcClient client(directory);
        const MiningWork work{genesis, client.mining_header(params.network, genesis)};
        check_header(work.header, params);
        write_file_new(args[1], encode_work(work));
        print_work(output, work);
    } else if (args[0] == "allocate" && args.size() == 2) {
        const LocalRpcClient client(directory);
        const auto range = client.allocate_mining_range(params.network, genesis);
        const MiningWork work{genesis, range.header};
        check_header(work.header, params);
        write_file_new(args[1], encode_work(work));
        print_work_fields(output, work);
        output << ",\"epoch\":\"" << hex(range.epoch) << "\",\"first\":\"" << range.first
               << "\",\"count\":" << range.count << "}\n";
    } else if (args[0] == "inspect" && args.size() == 2) {
        print_work(output, read_work(args[1], params, genesis));
    } else if (args[0] == "fetch-template" && args.size() == 2) {
        const LocalRpcClient client(directory);
        const auto block = client.mining_template(params.network, genesis);
        check_template(block, params);
        write_file_new(args[1], encode_template(block, genesis));
        print_template(output, block, genesis);
    } else if (args[0] == "inspect-template" && args.size() == 2) {
        print_template(output, read_template(args[1], params, genesis), genesis);
    } else if (args[0] == "review-template" && args.size() == 7) {
        const auto block = read_template(args[1], params, genesis);
        const MiningWork work{genesis, block.header};
        check_review(work, args[2], args[3]);
        const auto owner = parse_address(std::string(args[4]), params.network);
        const auto amount = integer(args[5]);
        const auto& outputs = block.transactions.front().outputs;
        if (outputs.size() != 1 || outputs.front().owner != owner || outputs.front().amount != amount)
            throw Error("mining template payout differs from reviewed address or amount");
        write_file_new(args[6], encode_work(work));
        print_work(output, work);
    } else if (args[0] == "search" && args.size() == 7) {
        const auto work = read_work(args[1], params, genesis);
        check_review(work, args[2], args[3]);
        const auto first = integer(args[4]);
        const auto count = integer(args[5]);
        if (count == 0 || count > max_attempts ||
            first > std::numeric_limits<std::uint64_t>::max() - (count - 1))
            throw Error("mining range must contain 1 to 10000000 nonces without wraparound");
        const auto target = target_from_bits(work.header.bits);
        auto header = work.header;
        header.nonce = first;
        const auto started = std::chrono::steady_clock::now();
        bool found = false;
        std::uint64_t attempted = 0;
        while (attempted < count) {
            ++attempted;
            if (block_id(header) <= target) {
                found = true;
                break;
            }
            // The final nonce may be UINT64_MAX, including on a miss.
            if (attempted < count) ++header.nonce;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        if (found) write_file_new(args[6], encode_proof(work, header.nonce));
        output << "{\"job\":\"" << hex(block_id(work.header)) << "\",\"first\":\"" << first
               << "\",\"attempts\":" << attempted << ",\"elapsed_ms\":" << elapsed
               << ",\"found\":" << (found ? "true" : "false");
        if (found) output << ",\"nonce\":\"" << header.nonce << "\",\"block\":\"" << hex(block_id(header)) << '"';
        output << "}\n";
    } else if (args[0] == "prove" && args.size() == 6) {
        const auto work = read_work(args[1], params, genesis);
        check_review(work, args[2], args[3]);
        auto solved = work.header;
        solved.nonce = integer(args[4]);
        if (!valid_proof(solved, params)) throw Error("external mining nonce does not meet target");
        write_file_new(args[5], encode_proof(work, solved.nonce));
        print_solution(output, work, solved);
    } else if (args[0] == "seal-template" && args.size() == 6) {
        auto block = read_template(args[1], params, genesis);
        const MiningWork work{genesis, block.header};
        check_review(work, args[3], args[4]);
        block.header = read_proof(args[2], work, params);
        write_file_new(args[5], encode_block(block));
        print_solution(output, work, block.header);
    } else if ((args[0] == "submit" && args.size() == 5) ||
               (args[0] == "submit-range" && args.size() == 7)) {
        const auto work = read_work(args[1], params, genesis);
        check_review(work, args[3], args[4]);
        const auto solved = read_proof(args[2], work, params);
        const LocalRpcClient client(directory);
        const bool allocated = args[0] == "submit-range";
        const auto epoch = allocated ? hash_from_hex(std::string(args[5])) : Hash{};
        const auto first = allocated ? integer(args[6]) : 0;
        if (allocated && (is_zero(epoch) || !mining_range_contains(first, solved.nonce)))
            throw Error("Mining proof outside the specified nonce range");
        std::optional<Hash> accepted;
        try {
            accepted = allocated ? client.submit_mining_range_proof(solved, genesis, epoch, first)
                                 : client.submit_mining_proof(solved, genesis);
        } catch (const std::exception& error) {
            throw Error(std::string("mining submission not acknowledged; verify selected chain before retry: ") +
                        error.what());
        }
        output << "{\"job\":\"" << hex(block_id(work.header)) << "\",\"status\":\""
               << (accepted ? "accepted" : "stale") << "\",\"block\":\"" << hex(block_id(solved))
               << "\",\"height\":" << solved.height << ",\"nonce\":\"" << solved.nonce << "\"}\n";
    } else {
        throw Error("unknown mining-work operation or wrong argument count; use --help");
    }
    if (!output) throw Error("cannot write mining work report");
}
} // namespace cupid
