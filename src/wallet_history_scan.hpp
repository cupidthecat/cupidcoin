// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"

namespace cupid::history_detail {

inline void accumulate(Amount& sum, Amount amount) {
    if (amount > MAX_MONEY || sum > MAX_MONEY - amount)
        throw Error("history amount exceeds money range");
    sum += amount;
}

/** Resolve selected-block inputs from the loaded undo and earlier regular
 * transactions. The visitor is synchronous and references expire on return. */
template<class Visitor>
void scan_transactions(const Block& block, const LedgerDelta& delta, Visitor&& visit) {
    std::map<Hash, const Transaction*> earlier;
    std::uint32_t position = 0;
    for (const auto& tx : block.transactions) {
        const auto txid = transaction_id(tx);
        std::vector<const TxOutput*> previous;
        previous.reserve(tx.inputs.size());
        for (const auto& input : tx.inputs) {
            const auto old = delta.spent.find(input.previous);
            if (old != delta.spent.end()) {
                previous.push_back(&old->second.output);
            } else {
                const auto prior = earlier.find(input.previous.txid);
                if (prior == earlier.end() || input.previous.index >= prior->second->outputs.size())
                    throw Error("history input missing from block and undo data");
                previous.push_back(&prior->second->outputs[input.previous.index]);
            }
        }
        visit(position++, txid, tx, previous);
        if (!tx.coinbase && !earlier.emplace(txid, &tx).second)
            throw Error("duplicate transaction in history block");
    }
}
} // namespace cupid::history_detail
