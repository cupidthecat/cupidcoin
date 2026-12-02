// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "chainstate_codec.hpp"
#include <algorithm>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0 || size > cupid::chainstate_codec::MAX_DELTA_BYTES + 1) return 0;
    const std::span<const cupid::Byte> bytes(data + 1, size - 1);
    try {
        cupid::Bytes encoded;
        switch (data[0]) {
        case 0: encoded = cupid::chainstate_codec::delta(cupid::chainstate_codec::delta(bytes)); break;
        case 1: encoded = cupid::chainstate_codec::coin(cupid::chainstate_codec::coin(bytes)); break;
        case 2: encoded = cupid::chainstate_codec::outpoint(cupid::chainstate_codec::outpoint(bytes)); break;
        default: return 0;
        }
        if (!std::equal(encoded.begin(), encoded.end(), bytes.begin(), bytes.end())) std::abort();
    } catch (const cupid::Error&) {}
    return 0;
}
