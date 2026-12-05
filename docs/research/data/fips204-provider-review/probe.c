// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include <stdint.h>
#include <stdio.h>

enum { Q = 8380417, N = 256, ROOT = 1753 };

// Match these internal declarations to the pinned dependency before linking.
struct poly_st { uint32_t coeff[N]; };
extern void ossl_ml_dsa_poly_ntt(struct poly_st *);
extern void ossl_ml_dsa_poly_ntt_inverse(struct poly_st *);
extern void ossl_ml_dsa_poly_ntt_mult(const struct poly_st *, const struct poly_st *, struct poly_st *);
extern uint32_t ossl_ml_dsa_key_compress_use_hint(uint32_t, uint32_t, uint32_t);

static uint32_t power(uint32_t base, unsigned exponent)
{
    uint64_t value = 1;
    while (exponent > 0) {
        if (exponent % 2)
            value = value * base % Q;
        base = (uint32_t)((uint64_t)base * base % Q);
        exponent /= 2;
    }
    return (uint32_t)value;
}

static unsigned reverse8(unsigned value)
{
    unsigned reversed = 0;
    for (int bit = 0; bit < 8; ++bit) {
        reversed = 2 * reversed + value % 2;
        value /= 2;
    }
    return reversed;
}

int main(void)
{
    struct poly_st one = {{1}};
    ossl_ml_dsa_poly_ntt(&one);
    for (unsigned basis = 0; basis < N; ++basis) {
        struct poly_st polynomial = {{0}};
        polynomial.coeff[basis] = 1;
        ossl_ml_dsa_poly_ntt(&polynomial);
        for (unsigned point = 0; point < N; ++point) {
            const uint32_t expected = power(ROOT, (2 * reverse8(point) + 1) * basis);
            if (polynomial.coeff[point] != expected) {
                fprintf(stderr, "NTT differs at basis %u point %u\n", basis, point);
                return 1;
            }
        }
        struct poly_st recovered;
        ossl_ml_dsa_poly_ntt_mult(&polynomial, &one, &recovered);
        ossl_ml_dsa_poly_ntt_inverse(&recovered);
        for (unsigned coeff = 0; coeff < N; ++coeff) {
            if (recovered.coeff[coeff] != (coeff == basis ? 1U : 0U)) {
                fprintf(stderr, "Inverse product differs at basis %u coefficient %u\n", basis, coeff);
                return 1;
            }
        }
    }
    puts("NTT: 65536 forward comparisons and 65536 inverse identity-product comparisons");
    const int moduli[] = {16, 44};
    for (unsigned i = 0; i < sizeof(moduli) / sizeof(moduli[0]); ++i) {
        const int modulus = moduli[i];
        const int width = (Q - 1) / modulus;
        const int gamma = width / 2;
        for (int r = 0; r < Q; ++r) {
            int low = r % width;
            if (low > gamma)
                low -= width;
            int high = (r - low) / width;
            if (r - low == Q - 1) {
                high = 0;
                --low;
            }
            for (int hint = 0; hint <= 1; ++hint) {
                const int expected = (modulus + high + hint * (low > 0 ? 1 : -1)) % modulus;
                if (ossl_ml_dsa_key_compress_use_hint((uint32_t)hint, (uint32_t)r, (uint32_t)gamma)
                    != (uint32_t)expected) {
                    fprintf(stderr, "UseHint differs at m=%d r=%d hint=%d\n", modulus, r, hint);
                    return 1;
                }
            }
        }
    }
    printf("UseHint: %u exhaustive comparisons across both gamma2 values\n", 4U * Q);
    return 0;
}
