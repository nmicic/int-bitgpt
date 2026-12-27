/*
 * bitgpt_int.c — integer-only inference for a bitgpt2 ternary stream model, on top of fp_math.h (Q16.48).
 *
 *   gcc -O2 -o bitgpt_int bitgpt_int.c      (needs fp_math.h, bitgpt_model.h and model_int.h from export_c.py next to it)
 *   ./bitgpt_int                             runs the ALU battery at 8/16/32/48 bits and prints a golden hash
 *   ./bitgpt_int dump N                      prints "op a b model truth" for N random cases (parity check vs torch)
 *
 * No floating point anywhere in the forward pass:
 *   - residual stream, embeddings, LayerNorm, softmax, GELU: Q16.48 fixed_t via fp_math.h
 *   - every Linear: int8 activations x int8 {-1,0,+1} weights, int32 accumulate, one fixed-point rescale
 * The model runs as a stream: one token at a time, a ring buffer of the last M_W keys/values per layer plus the
 * OP token. Work and memory per bit are constant -> it is a finite-state machine, so a bit-width beyond training
 * costs nothing and (with M_SIG_MOD) there is no width limit at all.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "fp_math.h"
#include "model_int.h"
#include "bitgpt_model.h"

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }

int main(int argc, char **argv) {
    model_init_constants();
    int widths[] = {8, 16, 32, 48, 64}, nw = 5;
    if (argc > 1 && !strcmp(argv[1], "dump")) {
        int N = argc > 2 ? atoi(argv[2]) : 50;
        for (int c = 0; c < N; c++) {
            int o = c % M_NOPS, n = widths[(c / M_NOPS) % 3];
            uint64_t a = rnd() & ((1ULL << n) - 1), b = rnd() & ((1ULL << n) - 1);
            printf("%s %d %llu %llu %llu %llu\n", M_OP_NAMES[o], n, (unsigned long long)a, (unsigned long long)b,
                   (unsigned long long)run_op(M_OP_IDS[o], a, b, n), (unsigned long long)truth(M_OP_NAMES[o], a, b, n));
        }
        return 0;
    }
    int trials = argc > 1 ? atoi(argv[1]) : 200;
    uint64_t hash = 1469598103934665603ULL;   /* FNV-1a over every model output bit: golden determinism hash */
    printf("model: d=%d L=%d(x%d) H=%d window=%d sig_mod=%d ops=", M_D, M_L, M_LOOP, M_H, M_W, M_SIG_MOD);
    for (int o = 0; o < M_NOPS; o++) printf("%s%s", M_OP_NAMES[o], o + 1 < M_NOPS ? "," : "\n");
    for (int wi = 0; wi < nw; wi++) {
        int n = widths[wi];
        if (!M_SIG_MOD && n > M_SIG_NONE) break;           /* learned sig table without --sig_mod: width limit */
        printf("n=%2d exact%%:", n);
        for (int o = 0; o < M_NOPS; o++) {
            int ok = 0;
            for (int c = 0; c < trials; c++) {
                uint64_t m = n == 64 ? ~0ULL : ((1ULL << n) - 1);
                uint64_t a = rnd() & m, b = rnd() & m;
                uint64_t r = run_op(M_OP_IDS[o], a, b, n);
                ok += r == truth(M_OP_NAMES[o], a, b, n);
                for (int i = 0; i < n; i++) { hash ^= (r >> i) & 1; hash *= 1099511628211ULL; }
            }
            printf(" %s %5.1f", M_OP_NAMES[o], 100.0 * ok / trials);
        }
        printf("\n");
    }
    printf("golden hash: %016llx\n", (unsigned long long)hash);
    return 0;
}
