/*
 * n1d_screen.c — N1d battery leg: the fixed 240-case Tier-1 screen
 * (identical generator/cases to tools/bitgpt_census.c) over every subset
 * of the canonical 12-edit head-row-swap universe U (SPIKES prereg
 * 2026-08-23). In-process weight pokes with restore, census-harness
 * pattern; semantics identical to a patched-header build (same weights
 * at screen time) — mechanism deviation recorded in run notes.
 *
 *   cc -O2 -o n1d_screen n1d_screen.c    (fp_math.h, bitgpt_model.h,
 *                                         model_int.h = alu_d32_s1337.h adjacent)
 *   ./n1d_screen <out.csv>
 *
 * CSV row per mask: mask,nmut,silent,fail_case,fail_op,fail_width
 * Gates enforced in-process:
 *   G-N1-A     baseline screen passes before any mutation (abort rc 3)
 *   G-N1d-C    mask 0 row must be silent (it IS the baseline screen);
 *              mask 4095 must fail (replicates the N1 sabotage result) — rc 4
 *   G-restore  after all masks, weights byte-restored and screen passes — rc 5
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "fp_math.h"
#define M_CONST
#include "model_int.h"
#include "bitgpt_model.h"

#define TRIALS 16
static const int WIDTHS[] = {8, 16, 32};
#define NWIDTH 3
#define NC (TRIALS * M_NOPS * NWIDTH)

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }

static int c_op[NC], c_n[NC];
static uint64_t c_a[NC], c_b[NC], c_r[NC];

static void gen_cases(void) {
    int c = 0;
    for (int wi = 0; wi < NWIDTH; wi++)
        for (int o = 0; o < M_NOPS; o++)
            for (int t = 0; t < TRIALS; t++, c++) {
                int n = WIDTHS[wi];
                uint64_t m = n == 64 ? ~0ULL : ((1ULL << n) - 1);
                c_op[c] = o; c_n[c] = n;
                c_a[c] = rnd() & m; c_b[c] = rnd() & m;
                c_r[c] = truth(M_OP_NAMES[o], c_a[c], c_b[c], n);
            }
}

static int screen(void) {
    for (int c = 0; c < NC; c++)
        if (run_op(M_OP_IDS[c_op[c]], c_a[c], c_b[c], c_n[c]) != c_r[c]) return c;
    return -1;
}

/* canonical U, SPIKES prereg order: bit k = k-th entry */
static const int  U_IDX[12] = {42, 43, 54, 55, 57, 58, 74, 75, 86, 87, 89, 90};
static const int8_t U_VAL[12] = {-1, -1, 1, -1, 1, 1, 1, 1, -1, 1, -1, -1};

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <out.csv>\n", argv[0]); return 2; }
    FILE *out = fopen(argv[1], "w");
    if (!out) { perror(argv[1]); return 2; }
    model_init_constants();
    gen_cases();
    if (screen() != -1) { fprintf(stderr, "G-N1-A ABORT: baseline fails the screen\n"); return 3; }

    int8_t *w = (int8_t *)head_w;
    int8_t orig[12];
    for (int k = 0; k < 12; k++) orig[k] = w[U_IDX[k]];

    fprintf(out, "mask,nmut,silent,fail_case,fail_op,fail_width\n");
    int silent0 = -2, silentF = -2;
    for (int m = 0; m < 4096; m++) {
        int n = 0;
        for (int k = 0; k < 12; k++)
            if (m >> k & 1) { w[U_IDX[k]] = U_VAL[k]; n++; }
        int fc = screen();
        for (int k = 0; k < 12; k++) w[U_IDX[k]] = orig[k];
        fprintf(out, "%d,%d,%d,%d,%s,%d\n", m, n, fc < 0, fc,
                fc < 0 ? "-" : M_OP_NAMES[c_op[fc]], fc < 0 ? -1 : c_n[fc]);
        if (m == 0) silent0 = fc < 0;
        if (m == 4095) silentF = fc < 0;
        if (m % 512 == 0) fprintf(stderr, "%d/4096\n", m);
    }
    if (silent0 != 1 || silentF != 0) {
        fprintf(stderr, "G-N1d-C ABORT: mask0 silent=%d (want 1), mask4095 silent=%d (want 0)\n",
                silent0, silentF);
        return 4;
    }
    if (screen() != -1) { fprintf(stderr, "G-restore ABORT: weights not restored\n"); return 5; }
    if (fclose(out) != 0) { perror("fclose"); return 2; }
    fprintf(stderr, "n1d_screen done: 4096 masks, gates G-N1-A/G-N1d-C/G-restore passed\n");
    return 0;
}
