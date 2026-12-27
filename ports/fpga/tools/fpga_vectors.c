// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
/*
 * fpga_vectors: oracle-derived test vectors for the FPGA port's phase gates.
 *
 *   fpga_vectors f4 <out-file>     F4 engine vectors (lane, round, layernorm,
 *                                  quantizer, matvec)
 *   fpga_vectors f5 <out-file>     F5 vectors: the F4 kinds plus attention,
 *                                  token and run
 *   fpga_vectors f6 <out-file>     F6 engine vectors: the F5 set, byte for
 *                                  byte, under an F6 header
 *   fpga_vectors f6-protocol <out-file> --image <model_image.bin>
 *                                  [--build-id <16 hex>]
 *                                  F6 host-link transcript: the wire bytes of
 *                                  every protocol case and the reply the
 *                                  device owes, from PROTOCOL.md
 *   fpga_vectors pack-check <image> check this program's ternary row packing
 *                                  against the pack_model image, word by word
 *
 * Every expected value is computed by the pinned oracle headers themselves
 * (fp_math.h, model_int.h, bitgpt_model.h, all under ORACLE.sha256).  The
 * program never re-implements an oracle primitive: the "mirror" below is the
 * orchestration of forward_token written out with capture hooks, built only
 * from the header's own layernorm(), fp_*() calls and its own tables, and it
 * is executed in lockstep with the header's forward_token() on the same token
 * stream.  Every mirror LayerNorm is compared element-wise with the header's
 * layernorm(), every mirror BitLinear with the header's bitlinear(), and the
 * mirror's logits with forward_token()'s after every token; the run bits are
 * compared with run_op().  Any divergence aborts before a vector is written.
 *
 * Directed vectors sit at the contract boundaries ORACLE_SEMANTICS.md names:
 * the nine amax values at which the quantizer scale is exactly zero, the
 * 127*2^33 boundary, the LayerNorm narrowing and var+EPS wraps, the
 * round_to_int wrap intervals, fp_abs(INT64_MIN), the safe_exp clamps and the
 * inverse-square-root branches.  The producer never divides by zero itself:
 * a vector whose oracle step would divide by zero is written with fault=1 and
 * no scale, which is the RTL's required behaviour (ERR_INTERNAL).
 *
 * Output format (text, LF, no blank lines):
 *   F4_VECTORS count=<N> model=<id> attn_scale=<hex> eps=<hex> tokens=<T>
 *   <N> vector lines, each one of
 *   lane   <name> <op> <a:hex128> <b:hex128> <expect:hex128> <check:full|low> <div0> <err>
 *   round  <name> <m:hex64> <r:int>
 *   ln     <name> <n> <affine> <degenerate> x:<hex64,...> g:<hex64,...|-> b:<hex64,...|-> out:<hex64,...>
 *   quant  <name> <n> <beta:hex64> <fault> xn:<hex64,...> amax:<hex64> s:<hex64> xq:<int,...> scale:<hex64|->
 *   matvec <name> <in> <outn> <bias_en> <relu> <residual> <dst_is_s> <dst_base> <scale:hex64>
 *          <fault> <rows_ok> w:<hex64,...|-> xq:<int,...> bias:<hex64,...|-> x:<hex64,...|->
 *          acc:<int|-> y:<hex64,...|->
 *   (matvec: w is the outn * in / 32 packed ternary words in image order,
 *   rows_ok the rows the engine must have written: outn, or the index of the
 *   row with the invalid code for fault 4, 0 for shape fault 3; acc is the
 *   last processed row's int32 accumulator; y the rows_ok results.)
 *   attn   <name> <it> <t> <fault> <nk> q:<32> k:<32> v:<32> kop:<32|-> vop:<32|->
 *          keys:<min(t,5)*32|-> vals:<min(t,5)*32|-> att:<32|->
 *   token  <name> <tok> <sig> <seg> <t> <fault> <degenerate> <chk:hex64> logits:<17|->
 *          x:<32|-> k:<96|-> v:<96|-> kop:<96|-> vop:<96|-> keys:<3*min(t,5)*32|->
 *          vals:<3*min(t,5)*32|->
 *   run    <name> <op_tok> <a:hex64> <b:hex64> <n> <fault> <r:hex64> <tokens> <chk:hex64>
 *          <degenerate> <poison|keep>
 *   (attn: the current q, k, v as arena A 64..159 hold them, the pre-state of
 *   the K/V memory this token may read (kop/vop when t >= 6, the previous
 *   visible tokens j0..t-1 in j order, each stored at slot j mod 6) and the
 *   32 attention outputs; everything else in the ring area must stay
 *   untouched.  token: the same pre-state for all three iterations, then the
 *   17 logits, the final x, the k and v each iteration must have stored at
 *   slot t mod 6 (and at kop/vop when t = 0), and chk, the fold
 *   chk = rotl(chk, 1) ^ logit over the 17 logits from 0.  run: run_op's
 *   result bits, the token count 3n + 1 and the fold continued over every
 *   logit of every token; poison asks the testbench to fill the ring area
 *   with canaries first, keep to leave the previous vector's ring in place.)
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fp_math.h"
#include "model_int.h"
#include "bitgpt_model.h"

#if !FP_MATH_HAS_INT128
#error "fpga_vectors needs the native 128-bit fp_math backend"
#endif

typedef unsigned __int128 u128;
typedef __int128 s128;

/* Lane opcodes, as in ARCHITECTURE.md / bitgpt_fixed_math_lane.sv. */
enum { OP_FP_MUL = 0, OP_WIDE_MUL = 1, OP_FP_DIV = 2, OP_WIDE_DIV = 3, OP_SAFE_EXP = 4, OP_INV_SQRT = 5 };

static FILE *out;
static long vector_count;

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "fpga_vectors: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

static void put_hex128(u128 v) {
    fprintf(out, "%016" PRIx64 "%016" PRIx64, (uint64_t)(v >> 64), (uint64_t)v);
}
static void put_hex64(fixed_t v) { fprintf(out, "%016" PRIx64, (uint64_t)v); }
static u128 sext(fixed_t v) { return (u128)(s128)v; }

static void put_vec(const char *tag, const fixed_t *v, int n) {
    fprintf(out, " %s:", tag);
    if (!v) { fputc('-', out); return; }
    for (int i = 0; i < n; i++) { if (i) fputc(',', out); put_hex64(v[i]); }
}

/* ------------------------------------------------------------------ */
/* Deterministic per-category sampler: keep the first FIRST occurrences, */
/* then every STRIDE-th.  Trace vectors are plentiful; the file stays     */
/* small enough for a simulation gate while covering each call site.      */
/* ------------------------------------------------------------------ */
typedef struct { long seen; int first; int stride; } sampler_t;
/* quiet suppresses every vector: the F6 protocol producer runs the model to
 * learn a RUN's result and its LN degeneracy without writing engine vectors. */
static int g_quiet;

static int sample(sampler_t *s) {
    long k = s->seen++;
    if (g_quiet) return 0;
    return k < s->first || (k % s->stride) == 0;
}

/* ------------------------------------------------------------------ */
/* Lane vectors                                                         */
/* ------------------------------------------------------------------ */
static void lane_vec(const char *name, int op, u128 a, u128 b, u128 expect, int full, int div0, int err) {
    fprintf(out, "lane %s %d ", name, op);
    put_hex128(a); fputc(' ', out); put_hex128(b); fputc(' ', out); put_hex128(expect);
    fprintf(out, " %s %d %d\n", full ? "full" : "low", div0, err);
    vector_count++;
}
static void vec_fp_mul(const char *name, fixed_t a, fixed_t b) { lane_vec(name, OP_FP_MUL, sext(a), sext(b), sext(fp_mul(a, b)), 1, 0, 0); }
static void vec_wide_mul(const char *name, fixed_t a, fixed_t b) { lane_vec(name, OP_WIDE_MUL, sext(a), sext(b), (u128)fp_w_muls(a, b), 1, 0, 0); }
static void vec_fp_div(const char *name, fixed_t a, fixed_t b) {
    if (b == 0) { lane_vec(name, OP_FP_DIV, sext(a), 0, 0, 1, 1, 0); return; }
    lane_vec(name, OP_FP_DIV, sext(a), sext(b), sext(fp_div(a, b)), 0, 0, 0);
}
static void vec_wide_div(const char *name, s128 a, s128 b) {
    if (b == 0) { lane_vec(name, OP_WIDE_DIV, (u128)a, 0, 0, 1, 1, 0); return; }
    lane_vec(name, OP_WIDE_DIV, (u128)a, (u128)b, (u128)fp_w_divs(a, b), 1, 0, 0);
}
static void vec_safe_exp(const char *name, fixed_t a) { lane_vec(name, OP_SAFE_EXP, sext(a), 0, sext(fp_safe_exp(a)), 1, 0, 0); }
static void vec_inv_sqrt(const char *name, fixed_t a) { lane_vec(name, OP_INV_SQRT, sext(a), 0, sext(fp_inv_sqrt(a)), 1, 0, 0); }

/* The nine amax values where fp_div(127*FP_ONE, amax) is exactly zero in
 * 64 bits (ORACLE_SEMANTICS.md, "the quotient is not protected"). */
static const fixed_t ZERO_SCALE_AMAX[9] = {
    4261412864LL, 4294967296LL, 8522825728LL, 17045651456LL, 34091302912LL,
    68182605824LL, 136365211648LL, 272730423296LL, 545460846592LL };

static void directed_lane_vectors(void) {
    char name[64];
    const fixed_t q127 = fp_from_int(M_QMAX);
    /* fp_mul: identities, signs, floor of negatives, extremes and wraps. */
    static const fixed_t m[][2] = {
        {0, 0}, {FP_ONE, FP_ONE}, {FP_ONE, -FP_ONE}, {-FP_ONE, -FP_ONE},
        {1, 1}, {-1, 1}, {-1, -1}, {1, -FP_ONE}, {-1, FP_ONE}, {3, -FP_ONE},
        {INT64_MAX, FP_ONE}, {INT64_MIN, FP_ONE}, {INT64_MIN, -FP_ONE}, {INT64_MIN, -1},
        {INT64_MAX, INT64_MAX}, {INT64_MIN, INT64_MIN}, {INT64_MIN, INT64_MAX},
        {0x0000ABCDEF123456LL, -0x00001234567890ABLL}, {FP_HALF, FP_HALF}, {-FP_HALF, FP_HALF},
        {FP_ONE + 1, FP_ONE - 1}, {0x7FFF000000000000LL, 2 * FP_ONE}, {-0x7FFF000000000000LL, 2 * FP_ONE},
        {(fixed_t)1 << 62, 4 * FP_ONE}, {-((fixed_t)1 << 62), 4 * FP_ONE} };
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) { snprintf(name, sizeof name, "fp_mul/d%zu", i); vec_fp_mul(name, m[i][0], m[i][1]); }
    /* wide_mul: full 128-bit products at the corners. */
    static const fixed_t w[][2] = {
        {0, 0}, {1, 1}, {-1, 1}, {-1, -1}, {INT64_MAX, INT64_MAX}, {INT64_MIN, INT64_MIN}, {INT64_MIN, INT64_MAX},
        {INT64_MIN, -1}, {INT64_MIN, 1}, {0x123456789ABCDEF0LL, -0x0FEDCBA987654321LL}, {FP_ONE, FP_ONE},
        {(fixed_t)0x7FFFFFFF, 0x1000000000000LL}, {-(fixed_t)0x80000000LL, 0x1000000000000LL} };
    for (size_t i = 0; i < sizeof w / sizeof w[0]; i++) { snprintf(name, sizeof name, "wide_mul/d%zu", i); vec_wide_mul(name, w[i][0], w[i][1]); }
    /* fp_div: the scale computation at its nine zero points and around them. */
    for (int i = 0; i < 9; i++) { snprintf(name, sizeof name, "fp_div/scale_zero%d", i); vec_fp_div(name, q127, ZERO_SCALE_AMAX[i]); }
    for (int i = 0; i < 9; i++) { snprintf(name, sizeof name, "fp_div/scale_zero%d_plus1", i); vec_fp_div(name, q127, ZERO_SCALE_AMAX[i] + 1); }
    for (int i = 0; i < 9; i++) { snprintf(name, sizeof name, "fp_div/scale_zero%d_minus1", i); vec_fp_div(name, q127, ZERO_SCALE_AMAX[i] - 1); }
    vec_fp_div("fp_div/scale_boundary", q127, 127LL << 33);          /* INT64_MIN */
    vec_fp_div("fp_div/scale_boundary_plus1", q127, (127LL << 33) + 1);
    vec_fp_div("fp_div/scale_boundary_minus1", q127, (127LL << 33) - 1);
    vec_fp_div("fp_div/scale_amax_min", q127, FP_ONE / 100000);
    vec_fp_div("fp_div/scale_amax_min_plus1", q127, FP_ONE / 100000 + 1);
    vec_fp_div("fp_div/scale_one", q127, FP_ONE);
    vec_fp_div("fp_div/scale_max", q127, INT64_MAX);
    /* near-zero and extreme denominators, both signs, and the zero itself. */
    static const fixed_t d[][2] = {
        {FP_ONE, 1}, {FP_ONE, -1}, {-FP_ONE, 1}, {-FP_ONE, -1}, {FP_ONE, 2}, {FP_ONE, -2}, {1, 1}, {-1, 1}, {1, -1},
        {INT64_MAX, 1}, {INT64_MIN, 1}, {INT64_MIN, -1}, {INT64_MAX, -1}, {INT64_MIN, INT64_MIN}, {INT64_MAX, INT64_MIN},
        {INT64_MIN, INT64_MAX}, {1, INT64_MAX}, {-1, INT64_MIN}, {3 * FP_ONE, 2 * FP_ONE}, {-3 * FP_ONE, 2 * FP_ONE},
        {3 * FP_ONE, -2 * FP_ONE}, {7, 3}, {-7, 3}, {7, -3}, {-7, -3}, {FP_ONE, 3 * FP_ONE}, {0, 5}, {0, -5},
        {3 * FP_ONE, 1LL << 24}, {12825629667855LL, -3936145938990613499LL} };
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) { snprintf(name, sizeof name, "fp_div/d%zu", i); vec_fp_div(name, d[i][0], d[i][1]); }
    vec_fp_div("fp_div/zero_den", FP_ONE, 0);
    vec_fp_div("fp_div/zero_den_neg", -FP_ONE, 0);
    vec_fp_div("fp_div/zero_den_zero", 0, 0);
    /* wide_div (the lane's fp_w_divs form): corners and the zero denominator. */
    vec_wide_div("wide_div/d0", ((s128)1 << 100) + 12345, 7);
    vec_wide_div("wide_div/d1", -(((s128)1 << 100) + 12345), 7);
    vec_wide_div("wide_div/d2", ((s128)1 << 100) + 12345, -7);
    vec_wide_div("wide_div/d3", (s128)INT64_MIN * 32, 32);
    vec_wide_div("wide_div/d4", (s128)INT64_MIN * 32, -1);
    vec_wide_div("wide_div/d5", -((s128)1 << 126), 3);
    vec_wide_div("wide_div/d6", (s128)0, -3);
    vec_wide_div("wide_div/zero_den", (s128)1 << 90, 0);
    /* safe_exp: the clamps, their neighbours, the extremes, a sweep of (-10,0]. */
    static const fixed_t e[] = {
        0, -1, 1, 10 * FP_ONE, 10 * FP_ONE + 1, 10 * FP_ONE - 1, -10 * FP_ONE, -10 * FP_ONE + 1, -10 * FP_ONE - 1,
        INT64_MAX, INT64_MIN, 11 * FP_ONE, -11 * FP_ONE, -FP_ONE, -2 * FP_ONE, -5 * FP_ONE, -9 * FP_ONE,
        -FP_HALF, -FP_ONE / 3, -7 * FP_ONE / 2, -(FP_ONE / 100000), -(FP_ONE / 7), 1 << 20, -(1 << 20),
        FP_ONE, 2 * FP_ONE, 9 * FP_ONE + FP_HALF };
    for (size_t i = 0; i < sizeof e / sizeof e[0]; i++) { snprintf(name, sizeof name, "safe_exp/d%zu", i); vec_safe_exp(name, e[i]); }
    /* inv_sqrt: nonpositive -> 0, all power-of-two ranges, saturation. */
    vec_inv_sqrt("inv_sqrt/zero", 0);
    vec_inv_sqrt("inv_sqrt/neg1", -1);
    vec_inv_sqrt("inv_sqrt/min", INT64_MIN);
    vec_inv_sqrt("inv_sqrt/negeps", -(FP_ONE / 100000));
    for (int k = 0; k < 63; k++) {
        snprintf(name, sizeof name, "inv_sqrt/pow%d", k); vec_inv_sqrt(name, (fixed_t)1 << k);
        if (k > 0) { snprintf(name, sizeof name, "inv_sqrt/pow%d_minus1", k); vec_inv_sqrt(name, ((fixed_t)1 << k) - 1); }
        snprintf(name, sizeof name, "inv_sqrt/pow%d_plus1", k); vec_inv_sqrt(name, ((fixed_t)1 << k) + 1);
    }
    vec_inv_sqrt("inv_sqrt/max", INT64_MAX);
    vec_inv_sqrt("inv_sqrt/eps", FP_ONE / 100000);
    vec_inv_sqrt("inv_sqrt/two", 2 * FP_ONE);
    vec_inv_sqrt("inv_sqrt/three", 3 * FP_ONE);
    vec_inv_sqrt("inv_sqrt/ten_thousand", fp_from_int(10000));
    vec_inv_sqrt("inv_sqrt/attn_dh", fp_from_int(DH));
    /* Undefined lane opcodes must be rejected with an error and zero data. */
    lane_vec("illegal/op6", 6, sext(FP_ONE), sext(FP_ONE), 0, 1, 0, 1);
    lane_vec("illegal/op7", 7, 0, 0, 0, 1, 0, 1);
}

/* ------------------------------------------------------------------ */
/* round_to_int + clamp, exactly as bitlinear applies it                */
/* ------------------------------------------------------------------ */
static int round_clamp(fixed_t v) {
    int r = round_to_int(v);
    if (r > M_QMAX) r = M_QMAX;
    if (r < -M_QMAX - 1) r = -M_QMAX - 1;
    return r;
}
static void round_vec(const char *name, fixed_t v) {
    fprintf(out, "round %s ", name); put_hex64(v); fprintf(out, " %d\n", round_clamp(v));
    vector_count++;
}
static void directed_round_vectors(void) {
    char name[64];
    const fixed_t w = INT64_MAX - ((fixed_t)1 << 47) + 1;      /* 2^63 - 2^47 */
    static const fixed_t base[] = { 0, 1, -1, FP_HALF, FP_HALF - 1, -FP_HALF, -FP_HALF + 1, -FP_HALF - 1, FP_ONE, -FP_ONE,
        127 * FP_ONE, 127 * FP_ONE + FP_HALF - 1, 127 * FP_ONE + FP_HALF, 128 * FP_ONE, -128 * FP_ONE, -128 * FP_ONE - FP_HALF,
        -128 * FP_ONE - FP_HALF - 1, -129 * FP_ONE, 1000 * FP_ONE, -1000 * FP_ONE, 5 * FP_ONE + FP_HALF, -5 * FP_ONE - FP_HALF,
        -5 * FP_ONE - FP_HALF + 1, 32767 * FP_ONE, -32768 * FP_ONE, INT64_MAX, INT64_MIN, INT64_MAX - 1, INT64_MIN + 1 };
    for (size_t i = 0; i < sizeof base / sizeof base[0]; i++) { snprintf(name, sizeof name, "round/d%zu", i); round_vec(name, base[i]); }
    /* the two 2^47-wide wrap intervals at the extremes (ORACLE_SEMANTICS.md) */
    round_vec("round/wrap_pos_edge", w);            /* 2^63 - 2^47: the add wraps */
    round_vec("round/wrap_pos_edge_minus1", w - 1);
    round_vec("round/wrap_pos_edge_plus1", w + 1);
    round_vec("round/wrap_neg_edge", -w);           /* -(2^63 - 2^47) */
    round_vec("round/wrap_neg_edge_plus1", -w + 1);
    round_vec("round/wrap_neg_edge_minus1", -w - 1);
    round_vec("round/wrap_neg_edge_minus2", -w - 2);
}

/* ------------------------------------------------------------------ */
/* LayerNorm mirror with capture, cross-checked against layernorm()     */
/* ------------------------------------------------------------------ */
typedef struct { int degenerate; } ln_info_t;

static void mirror_layernorm(const fixed_t *x, const fixed_t *g, const fixed_t *b, fixed_t *outv, int n, ln_info_t *info) {
    fp_w128 sum = fp_w_from_i64(0);
    for (int i = 0; i < n; i++) sum = fp_w_add(sum, fp_w_from_i64(x[i]));
    fixed_t mean = fp_w_to_i64(fp_w_divs(sum, fp_w_from_i64(n)));
    fp_w128 ss = fp_w_from_i64(0);
    for (int i = 0; i < n; i++) { fixed_t dd = x[i] - mean; ss = fp_w_add(ss, fp_w_muls(dd, dd)); }
    fixed_t var = fp_w_to_i64(fp_w_asr(fp_w_divs(ss, fp_w_from_i64(n)), FP_PRECISION));
    fixed_t arg = var + EPS;
    fixed_t inv = fp_inv_sqrt(arg);
    info->degenerate = arg <= 0;
    for (int i = 0; i < n; i++) { fixed_t v = fp_mul(x[i] - mean, inv); outv[i] = g ? fp_mul(v, g[i]) + b[i] : v; }
    /* cross-check against the header's own function */
    fixed_t ref[4 * M_D];
    layernorm(x, g, b, ref, n);
    if (memcmp(ref, outv, (size_t)n * sizeof(fixed_t)) != 0) die("mirror layernorm diverged from layernorm() (n=%d)", n);
}

static void ln_vec(const char *name, const fixed_t *x, const fixed_t *g, const fixed_t *b, int n) {
    fixed_t outv[4 * M_D]; ln_info_t info;
    mirror_layernorm(x, g, b, outv, n, &info);
    fprintf(out, "ln %s %d %d %d", name, n, g ? 1 : 0, info.degenerate);
    put_vec("x", x, n); put_vec("g", g, n); put_vec("b", b, n); put_vec("out", outv, n);
    fputc('\n', out);
    vector_count++;
}

static void directed_ln_vectors(void) {
    fixed_t x[4 * M_D], g[M_D], b[M_D];
    const fixed_t thr = 292842355012640566LL;   /* ORACLE_SEMANTICS.md step-5 narrowing threshold */
    for (int i = 0; i < M_D; i++) { g[i] = FP_ONE + (fixed_t)(i - 16) * (FP_ONE / 64); b[i] = (fixed_t)(i * 7 - 100) * (FP_ONE / 128); }
    memset(x, 0, sizeof x);
    ln_vec("ln/zeros32", x, NULL, NULL, M_D);
    ln_vec("ln/zeros32_affine", x, g, b, M_D);
    ln_vec("ln/zeros128", x, NULL, NULL, 4 * M_D);
    for (int i = 0; i < 4 * M_D; i++) x[i] = 3 * FP_ONE + 5;
    ln_vec("ln/constant32", x, NULL, NULL, M_D);
    ln_vec("ln/constant128", x, NULL, NULL, 4 * M_D);
    for (int i = 0; i < 4 * M_D; i++) x[i] = (i & 1) ? FP_ONE : -FP_ONE;
    ln_vec("ln/alternating32", x, g, b, M_D);
    ln_vec("ln/alternating128", x, NULL, NULL, 4 * M_D);
    for (int i = 0; i < 4 * M_D; i++) x[i] = -(fixed_t)(i + 1) * 3;   /* negative mean, truncation toward zero */
    ln_vec("ln/neg_trunc32", x, NULL, NULL, M_D);
    ln_vec("ln/neg_trunc128", x, NULL, NULL, 4 * M_D);
    for (int i = 0; i < 4 * M_D; i++) x[i] = (fixed_t)(i + 1) * 3;
    ln_vec("ln/pos_trunc32", x, g, b, M_D);
    memset(x, 0, sizeof x); x[5] = thr;
    ln_vec("ln/narrowing_wrap", x, NULL, NULL, M_D);          /* step 5 wraps: var negative */
    memset(x, 0, sizeof x); x[5] = thr - 1;
    ln_vec("ln/var_eps_wrap", x, NULL, NULL, M_D);            /* step 5 positive, var+EPS wraps */
    memset(x, 0, sizeof x); x[5] = thr - 1; 
    ln_vec("ln/var_eps_wrap_affine", x, g, b, M_D);
    memset(x, 0, sizeof x); x[5] = -thr;
    ln_vec("ln/narrowing_wrap_neg", x, NULL, NULL, M_D);
    memset(x, 0, sizeof x); x[7] = (fixed_t)1 << 57;
    ln_vec("ln/large_positive", x, NULL, NULL, M_D);
    for (int i = 0; i < M_D; i++) x[i] = (i == 0) ? INT64_MIN : 0;
    ln_vec("ln/int64_min_element", x, NULL, NULL, M_D);
    for (int i = 0; i < M_D; i++) x[i] = (i == 0) ? INT64_MAX : ((i == 1) ? INT64_MIN : 0);
    ln_vec("ln/extremes", x, g, b, M_D);
    for (int i = 0; i < M_D; i++) x[i] = (i & 1) ? INT64_MAX : INT64_MIN;
    ln_vec("ln/extremes_alternating", x, NULL, NULL, M_D);
    for (int i = 0; i < 4 * M_D; i++) x[i] = (fixed_t)(i * i) * (FP_ONE / 16) - 200 * FP_ONE;
    ln_vec("ln/quadratic128", x, NULL, NULL, 4 * M_D);
    for (int i = 0; i < M_D; i++) x[i] = (fixed_t)((i * 2654435761u) & 0xFFFFFFFFu) * 1000003LL - (fixed_t)0x7FFFFFFF * 500000LL;
    ln_vec("ln/hash32_affine", x, g, b, M_D);
    for (int i = 0; i < M_D; i++) x[i] = FP_ONE / 100000 * (fixed_t)(i - 15);   /* tiny variance near EPS */
    ln_vec("ln/tiny32", x, NULL, NULL, M_D);
}

/* ------------------------------------------------------------------ */
/* Quantizer mirror (bitlinear steps 2-5), cross-checked via bitlinear()*/
/* ------------------------------------------------------------------ */
typedef struct { fixed_t amax, s, scale; int fault; int8_t xq[4 * M_D]; } quant_t;

static void mirror_quantize(const fixed_t *xn, int in, fixed_t beta, quant_t *q) {
    fixed_t amax = AMAX_MIN;
    for (int i = 0; i < in; i++) if (fp_abs(xn[i]) > amax) amax = fp_abs(xn[i]);
    fixed_t s = fp_div(fp_from_int(M_QMAX), amax);
    for (int i = 0; i < in; i++) q->xq[i] = (int8_t)round_clamp(fp_mul(xn[i], s));
    q->amax = amax; q->s = s;
    if (s == 0) { q->fault = 1; q->scale = 0; return; }
    q->fault = 0; q->scale = fp_div(beta, s);
}

static void quant_vec(const char *name, const fixed_t *xn, int in, fixed_t beta) {
    quant_t q;
    mirror_quantize(xn, in, beta, &q);
    fprintf(out, "quant %s %d ", name, in); put_hex64(beta); fprintf(out, " %d", q.fault);
    put_vec("xn", xn, in);
    fprintf(out, " amax:"); put_hex64(q.amax);
    fprintf(out, " s:"); put_hex64(q.s);
    fprintf(out, " xq:"); for (int i = 0; i < in; i++) fprintf(out, "%s%d", i ? "," : "", q.xq[i]);
    fprintf(out, " scale:"); if (q.fault) fputc('-', out); else put_hex64(q.scale);
    fputc('\n', out);
    vector_count++;
}

static void directed_quant_vectors(void) {
    fixed_t xn[4 * M_D];
    char name[64];
    const fixed_t beta = QKV_W_BETA[0];
    memset(xn, 0, sizeof xn);
    quant_vec("quant/zeros32", xn, M_D, beta);                    /* amax = AMAX_MIN, wrapped s */
    quant_vec("quant/zeros128", xn, 4 * M_D, FC2_W_BETA[1]);
    for (int i = 0; i < 9; i++) {                                 /* exact zero scale: RTL must fault */
        memset(xn, 0, sizeof xn); xn[i * 3 % M_D] = (i & 1) ? -ZERO_SCALE_AMAX[i] : ZERO_SCALE_AMAX[i];
        xn[(i * 3 + 1) % M_D] = ZERO_SCALE_AMAX[i] / 2;
        snprintf(name, sizeof name, "quant/scale_zero%d", i); quant_vec(name, xn, M_D, beta);
    }
    memset(xn, 0, sizeof xn); xn[3] = 127LL << 33;                 /* s = INT64_MIN */
    quant_vec("quant/scale_boundary", xn, M_D, beta);
    memset(xn, 0, sizeof xn); xn[3] = (127LL << 33) + 1;
    quant_vec("quant/scale_boundary_plus1", xn, M_D, beta);
    memset(xn, 0, sizeof xn); xn[3] = (127LL << 33) - 1;
    quant_vec("quant/scale_boundary_minus1", xn, M_D, beta);
    for (int i = 0; i < M_D; i++) xn[i] = (i == 4) ? INT64_MIN : (fixed_t)(i - 16) * FP_ONE;   /* fp_abs wraps: excluded from amax */
    quant_vec("quant/abs_wrap", xn, M_D, beta);
    for (int i = 0; i < M_D; i++) xn[i] = (i == 4) ? INT64_MIN : 0;
    quant_vec("quant/abs_wrap_only", xn, M_D, beta);
    for (int i = 0; i < M_D; i++) xn[i] = (i == 4) ? INT64_MAX : (fixed_t)(i - 16) * FP_ONE;
    quant_vec("quant/int64_max", xn, M_D, beta);
    for (int i = 0; i < M_D; i++) xn[i] = (i == 4) ? INT64_MIN + 1 : (fixed_t)(i - 16) * FP_ONE;
    quant_vec("quant/int64_min_plus1", xn, M_D, beta);
    for (int i = 0; i < M_D; i++) xn[i] = (fixed_t)(i - 16) * (FP_ONE / 4);
    quant_vec("quant/ramp32", xn, M_D, PROJ_W_BETA[2]);
    for (int i = 0; i < 4 * M_D; i++) xn[i] = (fixed_t)(64 - i) * (FP_ONE / 16) + (fixed_t)i * 12345;
    quant_vec("quant/ramp128", xn, 4 * M_D, FC2_W_BETA[0]);
    for (int i = 0; i < M_D; i++) xn[i] = (i & 1) ? FP_ONE : -FP_ONE;
    quant_vec("quant/pm_one", xn, M_D, head_w_beta);             /* xq = +-127 exactly */
    for (int i = 0; i < M_D; i++) xn[i] = (i == 9) ? -FP_ONE : ((i == 10) ? FP_ONE - 1 : 0);
    quant_vec("quant/asymmetric", xn, M_D, FC1_W_BETA[1]);
    for (int i = 0; i < M_D; i++) xn[i] = (fixed_t)((i * 2654435761u) & 0xFFFFFFFFu) * 1000003LL - (fixed_t)0x7FFFFFFF * 500000LL;
    quant_vec("quant/hash32", xn, M_D, beta);
    for (int i = 0; i < M_D; i++) xn[i] = FP_ONE / 100000 * (fixed_t)(i - 15);   /* small values below AMAX_MIN */
    quant_vec("quant/below_amax_min", xn, M_D, beta);
    for (int i = 0; i < M_D; i++) xn[i] = (fixed_t)(i - 15) * (FP_ONE / 200000);
    quant_vec("quant/around_amax_min", xn, M_D, beta);
}

/* ------------------------------------------------------------------ */
/* BitLinear matvec vectors: bitlinear() steps 6-7 and forward_token()'s */
/* bias, ReLU and residual over the image's packed ternary rows.  The    */
/* expected rows use the header's own fp_w_muls()/fp_w_to_i64() and the  */
/* oracle's int32 accumulation, and every lockstep vector's rows are the */
/* forward mirror's own values, which bitlinear() and forward_token()    */
/* have already confirmed.                                               */
/* ------------------------------------------------------------------ */
typedef struct { int in, outn, bias_en, relu, residual, dst_is_s, dst_base; } mv_cfg_t;

/* The image's packing (pack_model.c, IMAGE.md): value i of a flat ternary
 * array at bits [2 * (i % 32) + 1 : 2 * (i % 32)] of little-endian word
 * i / 32; 00 = 0, 01 = +1, 10 = -1.  A row of `in` values is in / 32 words. */
static void pack_ternary(const int8_t *v, long n, uint64_t *words) {
    if (n % 32) die("ternary array length %ld is not a multiple of 32", n);
    for (long w = 0; w < n / 32; w++) words[w] = 0;
    for (long i = 0; i < n; i++) {
        uint64_t code = 0;
        if (v[i] == 1) code = 1; else if (v[i] == -1) code = 2;
        else if (v[i] != 0) die("weight %d is not ternary", v[i]);
        words[i / 32] |= code << (2 * (i % 32));
    }
}

/* One row: the oracle's accumulation (bitlinear() step 6), its scale product
 * (step 7) and forward_token()'s bias, ReLU and residual in that order. */
static int32_t mv_acc(const int8_t *xq, const int8_t *row, int in) {
    int32_t acc = 0;
    for (int i = 0; i < in; i++) acc += (int32_t)xq[i] * row[i];
    return acc;
}
static fixed_t mv_row(const mv_cfg_t *c, int32_t acc, fixed_t scale, const fixed_t *bias, const fixed_t *x, int o) {
    fixed_t y = fp_w_to_i64(fp_w_muls((int64_t)acc, scale));
    if (c->bias_en) y += bias[o];
    if (c->relu) y = y > 0 ? y : 0;
    if (c->residual) y += x[o];
    return y;
}

/* words: the packed rows the engine reads (a directed vector may carry an
 * invalid 11 code the int8 rows show as 0); wt: the int8 rows; x: the residual
 * (A[dst_base + o] before the command); ref: when given, every expected row must
 * equal it (the forward mirror's value). */
static void matvec_vec(const char *name, const mv_cfg_t *c, const uint64_t *words, const int8_t *wt, const int8_t *xq,
                       fixed_t scale, const fixed_t *bias, const fixed_t *x, int fault, int rows_ok, const fixed_t *ref) {
    const long nwords = (long)c->outn * (c->in / 32);
    fixed_t y[256];
    if (c->outn > 256 || rows_ok > c->outn) die("matvec vector %s: bad shape", name);
    for (int o = 0; o < rows_ok; o++) {
        y[o] = mv_row(c, mv_acc(xq, wt + (size_t)o * c->in, c->in), scale, bias, x, o);
        if (ref && y[o] != ref[o]) die("matvec row mirror diverged from the forward mirror (%s row %d)", name, o);
    }
    fprintf(out, "matvec %s %d %d %d %d %d %d %d ", name, c->in, c->outn, c->bias_en, c->relu, c->residual, c->dst_is_s, c->dst_base);
    put_hex64(scale);
    fprintf(out, " %d %d w:", fault, rows_ok);
    if (nwords == 0) fputc('-', out);
    for (long k = 0; k < nwords; k++) { if (k) fputc(',', out); fprintf(out, "%016" PRIx64, words[k]); }
    fprintf(out, " xq:"); for (int i = 0; i < c->in; i++) fprintf(out, "%s%d", i ? "," : "", xq[i]);
    put_vec("bias", c->bias_en ? bias : NULL, c->outn);
    put_vec("x", (c->residual && !c->dst_is_s) ? x : NULL, c->outn);
    const int last = fault == 3 ? -1 : (fault == 4 ? rows_ok : rows_ok - 1);
    fprintf(out, " acc:");
    if (last < 0) fputc('-', out); else fprintf(out, "%" PRId32, mv_acc(xq, wt + (size_t)last * c->in, c->in));
    put_vec("y", rows_ok ? y : NULL, rows_ok);
    fputc('\n', out);
    vector_count++;
}

static int8_t hash_ternary(long i, long seed) {
    uint64_t h = ((uint64_t)i + 1) * 0x9E3779B97F4A7C15ull + (uint64_t)seed * 0xD1B54A32D192ED03ull;
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
    return (int8_t)((h % 3) - 1);
}

/* A directed vector straight from x: the header's LayerNorm and the quantizer
 * mirror give xq and scale, the engine's rows must match bitlinear(x). */
static void matvec_from_x(const char *name, const fixed_t *x, int in, int outn, const int8_t *wt, fixed_t beta,
                          const fixed_t *bias, int dst_is_s, int dst_base) {
    fixed_t xn[4 * M_D], ref[4 * M_D];
    ln_info_t info;
    quant_t q;
    uint64_t words[256 * 4];
    mirror_layernorm(x, NULL, NULL, xn, in, &info);
    mirror_quantize(xn, in, beta, &q);
    if (q.fault) die("directed matvec %s reached a zero quantizer scale", name);
    bitlinear(x, in, outn, wt, beta, bias, ref);
    for (int o = 0; o < outn; o++) pack_ternary(wt + (size_t)o * in, in, words + (size_t)o * (in / 32));
    mv_cfg_t c = { in, outn, bias != NULL, 0, 0, dst_is_s, dst_base };
    matvec_vec(name, &c, words, wt, q.xq, q.scale, bias, NULL, 0, outn, ref);
}

static void directed_matvec_vectors(void) {
    static int8_t wt[256 * 128];
    static uint64_t words[256 * 4];
    int8_t xq[128];
    fixed_t bias[256], x[256], xin[4 * M_D];
    mv_cfg_t c;
#define ROWS(seed) do { for (long i = 0; i < 256L * 128; i++) wt[i] = hash_ternary(i, seed); } while (0)
#define PACK() do { for (int o = 0; o < c.outn; o++) pack_ternary(wt + (size_t)o * c.in, c.in, words + (size_t)o * (c.in / 32)); } while (0)
#define CFG(IN, OUTN, B, R, RES, S, DST) do { c.in = IN; c.outn = OUTN; c.bias_en = B; c.relu = R; c.residual = RES; c.dst_is_s = S; c.dst_base = DST; } while (0)
    for (int o = 0; o < 256; o++) { bias[o] = (fixed_t)(o - 128) * (FP_ONE / 8) + o; x[o] = (fixed_t)(1000003LL * (o + 1)) << 20; }

    /* xq = 0: every row is its bias */
    memset(xq, 0, sizeof xq); ROWS(1); CFG(32, 8, 1, 0, 0, 0, 256); PACK();
    matvec_vec("matvec/zeros32", &c, words, wt, xq, QKV_W_BETA[0], bias, x, 0, c.outn, NULL);
    /* accumulator extremes at in = 32: +-127 activations against +-1 rows */
    for (int i = 0; i < 128; i++) xq[i] = 127;
    for (int i = 0; i < 32; i++) { wt[i] = 1; wt[32 + i] = -1; wt[64 + i] = (i & 1) ? 1 : -1; wt[96 + i] = 0; }
    CFG(32, 4, 0, 0, 0, 0, 256); PACK();
    matvec_vec("matvec/acc_max32", &c, words, wt, xq, 1, bias, x, 0, c.outn, NULL);
    /* accumulator extremes at in = 128: -128 activations, +-1 rows, |acc| = 16384 */
    for (int i = 0; i < 128; i++) { xq[i] = -128; wt[i] = 1; wt[128 + i] = -1; wt[256 + i] = (i % 3 == 0) ? 1 : ((i % 3 == 1) ? -1 : 0); }
    CFG(128, 3, 0, 0, 0, 0, 256); PACK();
    matvec_vec("matvec/acc_min128", &c, words, wt, xq, 1, bias, x, 0, c.outn, NULL);
    /* the low 64 bits of acc * scale: INT64_MIN, -1, INT64_MAX, 0 and dense scales */
    memset(xq, 0, sizeof xq); xq[0] = 1; xq[1] = 1; xq[2] = 1; xq[3] = -1;
    for (long i = 0; i < 4 * 32; i++) wt[i] = 0;
    wt[0] = 1;                       /* acc = 1 */
    wt[32 + 3] = 1;                  /* acc = -1 */
    wt[64 + 0] = 1; wt[64 + 1] = 1; wt[64 + 2] = 1;   /* acc = 3 */
    wt[96 + 0] = 1; wt[96 + 1] = 1;  /* acc = 2 */
    CFG(32, 4, 0, 0, 0, 0, 256); PACK();
    matvec_vec("matvec/scale_int64_min", &c, words, wt, xq, INT64_MIN, bias, x, 0, c.outn, NULL);
    matvec_vec("matvec/scale_minus1", &c, words, wt, xq, -1, bias, x, 0, c.outn, NULL);
    matvec_vec("matvec/scale_int64_max", &c, words, wt, xq, INT64_MAX, bias, x, 0, c.outn, NULL);
    matvec_vec("matvec/scale_dense", &c, words, wt, xq, (fixed_t)0x0123456789ABCDEFLL, bias, x, 0, c.outn, NULL);
    matvec_vec("matvec/scale_dense_negative", &c, words, wt, xq, -(fixed_t)0x0FEDCBA987654321LL, bias, x, 0, c.outn, NULL);
    CFG(32, 4, 1, 0, 0, 0, 256);
    matvec_vec("matvec/scale_zero_bias", &c, words, wt, xq, 0, bias, x, 0, c.outn, NULL);
    /* bias wrap: acc = 1, scale = INT64_MAX, bias = INT64_MAX */
    for (int o = 0; o < 4; o++) bias[o] = INT64_MAX;
    matvec_vec("matvec/bias_wrap", &c, words, wt, xq, INT64_MAX, bias, x, 0, c.outn, NULL);
    for (int o = 0; o < 256; o++) bias[o] = (fixed_t)(o - 128) * (FP_ONE / 8) + o;
    /* ReLU: negative, zero and positive rows, with and without a bias */
    memset(xq, 0, sizeof xq); xq[0] = -5; xq[1] = 7; xq[2] = 3;
    for (long i = 0; i < 6 * 32; i++) wt[i] = 0;
    wt[0] = 1;                       /* acc = -5 */
    wt[32 + 5] = 1;                  /* acc = 0 */
    wt[64 + 1] = 1;                  /* acc = 7 */
    wt[96 + 0] = -1; wt[96 + 1] = -1; /* acc = -2 */
    wt[128 + 2] = 1;                 /* acc = 3 */
    wt[160 + 1] = -1;                /* acc = -7 */
    CFG(32, 6, 0, 1, 0, 0, 256); PACK();
    matvec_vec("matvec/relu", &c, words, wt, xq, FP_ONE, bias, x, 0, c.outn, NULL);
    for (int o = 0; o < 6; o++) bias[o] = (o & 1) ? -(7 * FP_ONE) : (3 * FP_ONE);
    CFG(32, 6, 1, 1, 0, 0, 256);
    matvec_vec("matvec/relu_bias", &c, words, wt, xq, FP_ONE, bias, x, 0, c.outn, NULL);
    /* residual: wrapping add of the destination row, and the bias -> ReLU -> residual order */
    for (int o = 0; o < 6; o++) x[o] = (o == 2) ? INT64_MAX : ((o == 0) ? INT64_MIN : (fixed_t)(o - 3) * 5);
    CFG(32, 6, 0, 0, 1, 0, 300);
    matvec_vec("matvec/residual_wrap", &c, words, wt, xq, FP_ONE, bias, x, 0, c.outn, NULL);
    for (int o = 0; o < 6; o++) { bias[o] = -(10 * FP_ONE); x[o] = -(5 * FP_ONE); }
    CFG(32, 6, 1, 1, 1, 0, 0);       /* relu clips acc*scale + bias to 0, then x is added: -5 stays */
    matvec_vec("matvec/relu_then_residual", &c, words, wt, xq, FP_ONE, bias, x, 0, c.outn, NULL);
    for (int o = 0; o < 256; o++) { bias[o] = (fixed_t)(o - 128) * (FP_ONE / 8) + o; x[o] = (fixed_t)(1000003LL * (o + 1)) << 20; }
    /* dense activations and rows, a dense scale, every destination */
    for (int i = 0; i < 128; i++) xq[i] = (int8_t)((i * 37 + 11) & 0xFF);
    xq[0] = -128; xq[1] = 127; xq[2] = -1; xq[3] = 1; xq[4] = 0;
    ROWS(7); CFG(32, 12, 1, 0, 0, 0, 500); PACK();
    matvec_vec("matvec/dense_a_top", &c, words, wt, xq, (fixed_t)0x7A3F19C2E5B60D41LL, bias, x, 0, c.outn, NULL);
    CFG(32, 4, 1, 0, 0, 1, 60); PACK();
    matvec_vec("matvec/dense_s_top", &c, words, wt, xq, (fixed_t)0x7A3F19C2E5B60D41LL, bias, x, 0, c.outn, NULL);
    CFG(128, 5, 1, 1, 0, 0, 192); PACK();
    matvec_vec("matvec/dense128_relu", &c, words, wt, xq, -(fixed_t)0x2B7E151628AED2A6LL, bias, x, 0, c.outn, NULL);
    CFG(128, 5, 1, 0, 1, 0, 0); PACK();
    matvec_vec("matvec/dense128_residual", &c, words, wt, xq, (fixed_t)0x3243F6A8885A308DLL, bias, x, 0, c.outn, NULL);
    /* the largest row count: 255 rows, rows_done = 255 */
    ROWS(11); CFG(32, 255, 0, 0, 0, 0, 1); PACK();
    matvec_vec("matvec/outn255", &c, words, wt, xq, 3, bias, x, 0, c.outn, NULL);
    /* real tensors straight from an activation, checked against bitlinear() */
    for (int i = 0; i < M_D; i++) xin[i] = (fixed_t)(i - 16) * (FP_ONE / 4) + (fixed_t)i * 77777;
    matvec_from_x("matvec/qkv_l0", xin, M_D, 3 * M_D, QKV_W[0], QKV_W_BETA[0], QKV_B[0], 0, 64);
    matvec_from_x("matvec/proj_l1", xin, M_D, M_D, PROJ_W[1], PROJ_W_BETA[1], PROJ_B[1], 0, 320);
    matvec_from_x("matvec/fc1_l2", xin, M_D, 4 * M_D, FC1_W[2], FC1_W_BETA[2], FC1_B[2], 0, 192);
    matvec_from_x("matvec/head", xin, M_D, M_VOCAB, head_w, head_w_beta, NULL, 1, 16);
    for (int i = 0; i < 4 * M_D; i++) xin[i] = (fixed_t)(64 - i) * (FP_ONE / 16) + (fixed_t)i * 12345;
    matvec_from_x("matvec/fc2_l0", xin, 4 * M_D, M_D, FC2_W[0], FC2_W_BETA[0], FC2_B[0], 0, 320);
    /* invalid code 11: fault 4 after the rows before it, none of that row */
    for (int i = 0; i < 128; i++) xq[i] = (int8_t)(i - 64);
    ROWS(3); CFG(32, 4, 1, 0, 0, 0, 256); PACK();
    wt[5] = 0; words[0] |= 3ull << (2 * 5);
    matvec_vec("matvec/invalid_row0", &c, words, wt, xq, FP_ONE, bias, x, 4, 0, NULL);
    ROWS(4); PACK();
    wt[2 * 32 + 31] = 0; words[2] |= 3ull << 62;
    matvec_vec("matvec/invalid_row2_last", &c, words, wt, xq, FP_ONE, bias, x, 4, 2, NULL);
    ROWS(5); CFG(128, 3, 0, 0, 0, 0, 256); PACK();
    wt[1 * 128 + 127] = 0; words[1 * 4 + 3] |= 3ull << 62;
    matvec_vec("matvec/invalid128_word3", &c, words, wt, xq, FP_ONE, bias, x, 4, 1, NULL);
    ROWS(6); CFG(32, 2, 0, 0, 1, 0, 40); PACK();
    for (int i = 0; i < 32; i++) wt[32 + i] = 0;
    words[1] = ~0ull;
    matvec_vec("matvec/invalid_all_row1", &c, words, wt, xq, FP_ONE, bias, x, 4, 1, NULL);
    /* shape faults: nothing written, rows_done = 0 */
    ROWS(8); CFG(64, 2, 0, 0, 0, 0, 256); PACK();
    matvec_vec("matvec/shape_in64", &c, words, wt, xq, FP_ONE, bias, x, 3, 0, NULL);
    CFG(32, 0, 0, 0, 0, 0, 256);
    matvec_vec("matvec/shape_outn0", &c, words, wt, xq, FP_ONE, bias, x, 3, 0, NULL);
    CFG(32, 20, 1, 0, 0, 0, 500); PACK();
    matvec_vec("matvec/shape_a_overflow", &c, words, wt, xq, FP_ONE, bias, x, 3, 0, NULL);
    CFG(32, 8, 0, 0, 0, 1, 60); PACK();
    matvec_vec("matvec/shape_s_overflow", &c, words, wt, xq, FP_ONE, bias, x, 3, 0, NULL);
    CFG(32, 4, 0, 0, 1, 1, 16); PACK();
    matvec_vec("matvec/shape_residual_s", &c, words, wt, xq, FP_ONE, bias, x, 3, 0, NULL);
#undef ROWS
#undef PACK
#undef CFG
}

/* ------------------------------------------------------------------ */
/* Forward mirror with trace capture                                     */
/* ------------------------------------------------------------------ */
static fixed_t m_kring[M_LOOP][M_W][M_D], m_vring[M_LOOP][M_W][M_D];
static fixed_t m_kop[M_LOOP][M_D], m_vop[M_LOOP][M_D];

static sampler_t smp_ln_affine = {0, 6, 97}, smp_ln32 = {0, 6, 131}, smp_ln128 = {0, 6, 53};
static sampler_t smp_q[5] = { {0, 4, 61}, {0, 4, 67}, {0, 4, 71}, {0, 4, 73}, {0, 4, 37} };  /* qkv proj fc1 fc2 head */
static sampler_t smp_mv[5] = { {0, 3, 59}, {0, 3, 79}, {0, 3, 83}, {0, 3, 89}, {0, 3, 41} };  /* qkv proj fc1 fc2 head */
static const int MV_DST[5] = { 64, 0, 192, 0, 16 };   /* arena slot of each shape's result: qkv, x (in place), tmp, x, logits (S) */
static sampler_t smp_mul_ln = {0, 8, 4099}, smp_mul_attn = {0, 8, 2999}, smp_mul_out = {0, 8, 3001};
static sampler_t smp_wmul_sq = {0, 8, 1999}, smp_wmul_acc = {0, 8, 2003};
static sampler_t smp_div_s = {0, 6, 89}, smp_div_scale = {0, 6, 97}, smp_div_p = {0, 6, 211};
static sampler_t smp_exp = {0, 8, 149}, smp_isq = {0, 8, 173};
static long trace_token_index;

/* F5: the token-level state the sequencer must reproduce */
static int g_f5;                      /* emit attention, token and run vectors */
static uint64_t g_chk;                /* the logit fold across the current run */
static int g_tok_degenerate, g_run_degenerate;
static sampler_t smp_attn = {0, 12, 41};
static long g_trace_case;

static void trace_name(char *buf, size_t n, const char *kind, long k) {
    snprintf(buf, n, "%s/t%ld_%ld", kind, trace_token_index, k);
}

static void capture_layernorm(const fixed_t *x, const fixed_t *g, const fixed_t *b, int n) {
    char name[64];
    sampler_t *s = g ? &smp_ln_affine : (n == M_D ? &smp_ln32 : &smp_ln128);
    if (sample(s)) { trace_name(name, sizeof name, g ? "ln_affine" : (n == M_D ? "ln32" : "ln128"), s->seen); ln_vec(name, x, g, b, n); }
    /* lane operands inside the LayerNorm: squares (wide_mul), inv_sqrt argument, normalization products */
    fp_w128 sum = fp_w_from_i64(0);
    for (int i = 0; i < n; i++) sum = fp_w_add(sum, fp_w_from_i64(x[i]));
    fixed_t mean = fp_w_to_i64(fp_w_divs(sum, fp_w_from_i64(n)));
    fp_w128 ss = fp_w_from_i64(0);
    for (int i = 0; i < n; i++) {
        fixed_t dd = x[i] - mean;
        if (sample(&smp_wmul_sq)) { trace_name(name, sizeof name, "wide_mul_sq", smp_wmul_sq.seen); vec_wide_mul(name, dd, dd); }
        ss = fp_w_add(ss, fp_w_muls(dd, dd));
    }
    fixed_t var = fp_w_to_i64(fp_w_asr(fp_w_divs(ss, fp_w_from_i64(n)), FP_PRECISION));
    if (sample(&smp_isq)) { trace_name(name, sizeof name, "inv_sqrt", smp_isq.seen); vec_inv_sqrt(name, var + EPS); }
    fixed_t inv = fp_inv_sqrt(var + EPS);
    for (int i = 0; i < n; i++) {
        if (sample(&smp_mul_ln)) { trace_name(name, sizeof name, "fp_mul_ln", smp_mul_ln.seen); vec_fp_mul(name, x[i] - mean, inv); }
        if (g && sample(&smp_mul_out)) { trace_name(name, sizeof name, "fp_mul_gain", smp_mul_out.seen); vec_fp_mul(name, fp_mul(x[i] - mean, inv), g[i]); }
    }
}

/* The header's bitlinear with its five steps written out; the result is
 * compared with bitlinear() itself before it is used. */
/* relu and residual are forward_token()'s post-operations on this call's rows:
 * tmp > 0 ? tmp : 0 after FC1, x[i] += y[i] after PROJ and FC2.  They are
 * applied here so that the matvec vectors carry the forward's own values. */
static void mirror_bitlinear(int shape, const fixed_t *x, int in, int outn, const int8_t *wt, fixed_t beta, const fixed_t *bias,
                             int relu, fixed_t *residual, fixed_t *y) {
    fixed_t xn[4 * M_D], x_before[4 * M_D];
    char name[64];
    ln_info_t info;
    capture_layernorm(x, NULL, NULL, in);
    mirror_layernorm(x, NULL, NULL, xn, in, &info);
    g_tok_degenerate |= info.degenerate;
    quant_t q;
    mirror_quantize(xn, in, beta, &q);
    if (q.fault) die("trace reached a zero quantizer scale");
    if (sample(&smp_q[shape])) { trace_name(name, sizeof name, "quant", smp_q[shape].seen); quant_vec(name, xn, in, beta); }
    if (sample(&smp_div_s)) { trace_name(name, sizeof name, "fp_div_s", smp_div_s.seen); vec_fp_div(name, fp_from_int(M_QMAX), q.amax); }
    if (sample(&smp_div_scale)) { trace_name(name, sizeof name, "fp_div_scale", smp_div_scale.seen); vec_fp_div(name, beta, q.s); }
    for (int o = 0; o < outn; o++) {
        int32_t acc = 0;
        const int8_t *row = wt + (size_t)o * in;
        for (int i = 0; i < in; i++) acc += (int32_t)q.xq[i] * row[i];
        if (sample(&smp_wmul_acc)) { trace_name(name, sizeof name, "wide_mul_acc", smp_wmul_acc.seen); vec_wide_mul(name, (int64_t)acc, q.scale); }
        y[o] = fp_w_to_i64(fp_w_muls((int64_t)acc, q.scale)) + (bias ? bias[o] : 0);
    }
    fixed_t ref[4 * M_D];
    bitlinear(x, in, outn, wt, beta, bias, ref);
    if (memcmp(ref, y, (size_t)outn * sizeof(fixed_t)) != 0) die("mirror bitlinear diverged from bitlinear() (shape %d)", shape);
    if (relu) for (int o = 0; o < outn; o++) y[o] = y[o] > 0 ? y[o] : 0;
    if (residual) for (int o = 0; o < outn; o++) { x_before[o] = residual[o]; residual[o] += y[o]; y[o] = residual[o]; }
    if (sample(&smp_mv[shape])) {
        static uint64_t words[4 * M_D * 4];
        trace_name(name, sizeof name, "matvec", smp_mv[shape].seen);
        for (int o = 0; o < outn; o++) pack_ternary(wt + (size_t)o * in, in, words + (size_t)o * (in / 32));
        mv_cfg_t c = { in, outn, bias != NULL, relu, residual != NULL, shape == 4, MV_DST[shape] };
        matvec_vec(name, &c, words, wt, q.xq, q.scale, bias, residual ? x_before : NULL, 0, outn, y);
    }
}


/* ------------------------------------------------------------------ */
/* F5: attention, token and run vectors                                 */
/* ------------------------------------------------------------------ */

static uint64_t fold_logit(uint64_t chk, fixed_t v) { return ((chk << 1) | (chk >> 63)) ^ (uint64_t)v; }

/* The K/V memory a token at position t may read, taken before the token
 * stores anything: kop/vop of every iteration and the previous visible
 * tokens j0..t-1 (j0 = max(0, t - 5)) in j order, nprev = min(t, 5) of them. */
typedef struct {
    fixed_t kop[M_LOOP][M_D], vop[M_LOOP][M_D];
    fixed_t k[M_LOOP][(M_W - 1) * M_D], v[M_LOOP][(M_W - 1) * M_D];
    int nprev;
} pre_state_t;

static void snapshot_pre(pre_state_t *p, int t) {
    int j0 = t - M_W + 1; if (j0 < 0) j0 = 0;
    memset(p, 0, sizeof *p);
    p->nprev = t - j0;
    for (int it = 0; it < M_LOOP; it++) {
        memcpy(p->kop[it], m_kop[it], sizeof p->kop[it]);
        memcpy(p->vop[it], m_vop[it], sizeof p->vop[it]);
        for (int j = j0; j < t; j++) {
            memcpy(p->k[it] + (j - j0) * M_D, m_kring[it][j % M_W], sizeof(fixed_t) * M_D);
            memcpy(p->v[it] + (j - j0) * M_D, m_vring[it][j % M_W], sizeof(fixed_t) * M_D);
        }
    }
}

/* The header's attention step (forward_token(), the per-head loop) written
 * out: the visible keys in the oracle's order, dot products with wrapping
 * accumulation, ATTN_SCALE applied by fp_mul, the running max, safe_exp of
 * the differences, the probabilities hoisted out of the d loop (O1: the same
 * fp_div value for every d) and the weighted sum of the values.  `capture`
 * adds the trace's lane operand samples. */
static void mirror_attention(const fixed_t *q, const fixed_t *const *kk, const fixed_t *const *vv, int nk, fixed_t *att, int capture) {
    char name[64];
    for (int hd = 0; hd < M_H; hd++) {
        fixed_t sc[M_W + 1], mx = INT64_MIN;
        for (int n = 0; n < nk; n++) {
            fixed_t dot = 0;
            for (int d = 0; d < DH; d++) {
                if (capture && sample(&smp_mul_attn)) { trace_name(name, sizeof name, "fp_mul_qk", smp_mul_attn.seen); vec_fp_mul(name, q[hd * DH + d], kk[n][hd * DH + d]); }
                dot += fp_mul(q[hd * DH + d], kk[n][hd * DH + d]);
            }
            sc[n] = fp_mul(dot, ATTN_SCALE);
            if (sc[n] != (dot >> 2)) die("ATTN_SCALE shift identity failed");   /* O4 */
            if (sc[n] > mx) mx = sc[n];
        }
        fixed_t sum = 0;
        for (int n = 0; n < nk; n++) {
            if (capture && sample(&smp_exp)) { trace_name(name, sizeof name, "safe_exp", smp_exp.seen); vec_safe_exp(name, sc[n] - mx); }
            sc[n] = fp_safe_exp(sc[n] - mx);
            sum += sc[n];
        }
        fixed_t p[M_W + 1];
        for (int n = 0; n < nk; n++) {
            if (capture && sample(&smp_div_p)) { trace_name(name, sizeof name, "fp_div_p", smp_div_p.seen); vec_fp_div(name, sc[n], sum); }
            p[n] = fp_div(sc[n], sum);   /* O1: hoisted; identical value per (n) */
        }
        for (int d = 0; d < DH; d++) {
            fixed_t o = 0;
            for (int n = 0; n < nk; n++) {
                if (capture && sample(&smp_mul_attn)) { trace_name(name, sizeof name, "fp_mul_pv", smp_mul_attn.seen); vec_fp_mul(name, p[n], vv[n][hd * DH + d]); }
                o += fp_mul(p[n], vv[n][hd * DH + d]);
            }
            att[hd * DH + d] = o;
        }
    }
}

/* One ATTENTION command: q, k, v in arena A, the pre-state of iteration it's
 * K/V memory, the expected att.  prev_k/prev_v hold min(t, 5) vectors of M_D
 * in j order.  ref, when given, must equal the recomputation. */
static void attn_vec(const char *name, int it, int t, int fault, const fixed_t *q, const fixed_t *k, const fixed_t *v,
                     const fixed_t *kop, const fixed_t *vop, const fixed_t *prev_k, const fixed_t *prev_v, const fixed_t *ref) {
    const int nprev = t < M_W - 1 ? t : M_W - 1;
    const int use_op = t >= M_W;
    const fixed_t *kk[M_W + 1], *vv[M_W + 1];
    fixed_t att[M_D];
    int nk = 0;
    if (use_op) {
        if (!kop || !vop) die("attn vector %s: t=%d needs kop/vop", name, t);
        kk[nk] = kop; vv[nk] = vop; nk++;
    }
    for (int j = 0; j < nprev; j++) { kk[nk] = prev_k + j * M_D; vv[nk] = prev_v + j * M_D; nk++; }
    kk[nk] = k; vv[nk] = v; nk++;
    if (!fault) {
        mirror_attention(q, kk, vv, nk, att, 0);
        if (ref && memcmp(ref, att, sizeof att) != 0) die("attention recomputation diverged from the forward mirror (%s)", name);
    }
    fprintf(out, "attn %s %d %d %d %d", name, it, t, fault, fault ? 0 : nk);
    put_vec("q", q, M_D); put_vec("k", k, M_D); put_vec("v", v, M_D);
    put_vec("kop", use_op ? kop : NULL, M_D); put_vec("vop", use_op ? vop : NULL, M_D);
    put_vec("keys", nprev ? prev_k : NULL, nprev * M_D); put_vec("vals", nprev ? prev_v : NULL, nprev * M_D);
    put_vec("att", fault ? NULL : att, M_D);
    fputc('\n', out);
    vector_count++;
}

/* One TOKEN command: the pre-state for all three iterations, the logits, the
 * final x, and the k/v each iteration stored (the ring's slot t after the
 * token).  A fault vector carries only the token fields. */
static void token_vec(const char *name, int tok, int sig, int seg, int t, int fault, int degenerate, const pre_state_t *pre,
                      const fixed_t *logits, const fixed_t *x) {
    const int use_op = t >= M_W;
    const int nprev = pre->nprev;
    uint64_t chk = 0;
    fixed_t kk[M_LOOP * M_D], vv[M_LOOP * M_D];
    fixed_t keys[M_LOOP * (M_W - 1) * M_D], vals[M_LOOP * (M_W - 1) * M_D];
    if (!fault) {
        for (int i = 0; i < M_VOCAB; i++) chk = fold_logit(chk, logits[i]);
        for (int it = 0; it < M_LOOP; it++) {
            memcpy(kk + it * M_D, m_kring[it][t % M_W], sizeof(fixed_t) * M_D);
            memcpy(vv + it * M_D, m_vring[it][t % M_W], sizeof(fixed_t) * M_D);
            memcpy(keys + it * nprev * M_D, pre->k[it], sizeof(fixed_t) * (size_t)nprev * M_D);
            memcpy(vals + it * nprev * M_D, pre->v[it], sizeof(fixed_t) * (size_t)nprev * M_D);
        }
    }
    fprintf(out, "token %s %d %d %d %d %d %d ", name, tok, sig, seg, t, fault, degenerate);
    put_hex64((fixed_t)chk);
    put_vec("logits", fault ? NULL : logits, M_VOCAB);
    put_vec("x", fault ? NULL : x, M_D);
    put_vec("k", fault ? NULL : kk, M_LOOP * M_D);
    put_vec("v", fault ? NULL : vv, M_LOOP * M_D);
    put_vec("kop", (!fault && use_op) ? &pre->kop[0][0] : NULL, M_LOOP * M_D);
    put_vec("vop", (!fault && use_op) ? &pre->vop[0][0] : NULL, M_LOOP * M_D);
    put_vec("keys", (!fault && nprev) ? keys : NULL, M_LOOP * nprev * M_D);
    put_vec("vals", (!fault && nprev) ? vals : NULL, M_LOOP * nprev * M_D);
    fputc('\n', out);
    vector_count++;
}

static void run_vec(const char *name, int op_tok, uint64_t a, uint64_t b, int n, int fault, uint64_t r, long tokens,
                    uint64_t chk, int degenerate, const char *ring) {
    fprintf(out, "run %s %d ", name, op_tok);
    put_hex64((fixed_t)a); fputc(' ', out); put_hex64((fixed_t)b);
    fprintf(out, " %d %d ", n, fault); put_hex64((fixed_t)r);
    fprintf(out, " %ld ", tokens); put_hex64((fixed_t)chk);
    fprintf(out, " %d %s\n", degenerate, ring);
    vector_count++;
}

/* Deterministic operands for the directed attention vectors. */
static fixed_t pseudo(long i, long seed) {
    uint64_t h = (uint64_t)i * 0x9E3779B97F4A7C15ULL + (uint64_t)seed * 0xD1B54A32D192ED03ULL + 0x632BE59BD9B4E019ULL;
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ULL; h ^= h >> 32; h *= 0x94D049BB133111EBULL; h ^= h >> 29;
    return (fixed_t)h;
}
static void fill(fixed_t *v, int n, long seed, int shift) { for (int i = 0; i < n; i++) v[i] = pseudo(i, seed) >> shift; }

/* Directed attention: every membership case of the window (t = 0, inside the
 * first window, t = 5 -> 6 where kop/vop enter, the first wrap at t = 11 -> 12,
 * the trace's last position 192, the 8-bit maximum 255), all-zero scores,
 * the safe_exp lower clamp, int64 extremes with wrapping sums, all-negative
 * dots, and the shape fault for it = 3. */
static void directed_attn_vectors(void) {
    static fixed_t q[M_D], k[M_D], v[M_D], kop[M_D], vop[M_D], pk[(M_W - 1) * M_D], pv[(M_W - 1) * M_D];
    enum { PLAIN, ZEROS, CLAMP, EXTREME, NEG };
    const struct { const char *name; int it, t, kind; } cases[] = {
        {"attn/t0", 0, 0, PLAIN}, {"attn/t1", 1, 1, PLAIN}, {"attn/t4", 2, 4, PLAIN}, {"attn/t5", 0, 5, PLAIN},
        {"attn/t6", 1, 6, PLAIN}, {"attn/t7", 2, 7, PLAIN}, {"attn/t11", 0, 11, PLAIN}, {"attn/t12", 1, 12, PLAIN},
        {"attn/t192", 2, 192, PLAIN}, {"attn/t255", 0, 255, PLAIN}, {"attn/zeros", 0, 6, ZEROS},
        {"attn/clamp", 1, 6, CLAMP}, {"attn/extreme", 2, 6, EXTREME}, {"attn/neg", 0, 3, NEG},
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        const long seed = 1000 + 16 * (long)c;
        const int shift = cases[c].kind == EXTREME ? 0 : 13;   /* +-4.0, or the full int64 range */
        fill(q, M_D, seed, shift); fill(k, M_D, seed + 1, shift); fill(v, M_D, seed + 2, shift);
        fill(kop, M_D, seed + 3, shift); fill(vop, M_D, seed + 4, shift);
        fill(pk, (M_W - 1) * M_D, seed + 5, shift); fill(pv, (M_W - 1) * M_D, seed + 6, shift);
        switch (cases[c].kind) {
            case ZEROS: memset(q, 0, sizeof q); break;
            case CLAMP:   /* the current key scores +256, every other key -256: exp(-512) is the lower clamp */
                for (int d = 0; d < M_D; d++) { q[d] = 4 * FP_ONE; k[d] = 16 * FP_ONE; kop[d] = -16 * FP_ONE; }
                for (int i = 0; i < (M_W - 1) * M_D; i++) pk[i] = -16 * FP_ONE;
                break;
            case EXTREME:
                for (int d = 0; d < M_D; d++) { q[d] = (d & 1) ? INT64_MIN : INT64_MAX; k[d] = (d & 1) ? INT64_MAX : INT64_MIN; v[d] = INT64_MAX; }
                break;
            case NEG:     /* every product negative */
                for (int d = 0; d < M_D; d++) { q[d] = fp_abs(q[d]); k[d] = -fp_abs(k[d]); kop[d] = -fp_abs(kop[d]); }
                for (int i = 0; i < (M_W - 1) * M_D; i++) pk[i] = -fp_abs(pk[i]);
                break;
            default: break;
        }
        const int use_op = cases[c].t >= M_W;
        attn_vec(cases[c].name, cases[c].it, cases[c].t, 0, q, k, v, use_op ? kop : NULL, use_op ? vop : NULL, pk, pv, NULL);
    }
    fill(q, M_D, 7, 13); fill(k, M_D, 8, 13); fill(v, M_D, 9, 13);
    attn_vec("attn/it3_shape", 3, 0, 1, q, k, v, NULL, NULL, pk, pv, NULL);
}

/* Shape faults of the sequencer kinds: a token id, signal or segment outside
 * the tables (the embedding unit's fault, before any store), a run of 0 or
 * more than 64 bits (the sequencer's own check, before any token) and a run
 * whose operation token is outside the vocabulary (faults in its first
 * token: 0 tokens completed). */
static void directed_f5_faults(void) {
    pre_state_t none;
    memset(&none, 0, sizeof none);
    token_vec("token/tok17_shape", M_VOCAB, 0, SEG_OP, 0, 1, 0, &none, NULL, NULL);
    token_vec("token/sig5_shape", BIT0, M_NSIG, SEG_A, 0, 1, 0, &none, NULL, NULL);
    token_vec("token/seg5_shape", BIT0, 0, 5, 0, 1, 0, &none, NULL, NULL);
    run_vec("run/n0_shape", M_OP_IDS[3], 0xA5, 0x3C, 0, 1, 0, 0, 0, 0, "keep");
    run_vec("run/n65_shape", M_OP_IDS[3], 0xA5, 0x3C, 65, 1, 0, 0, 0, 0, "keep");
    run_vec("run/tok17_shape", M_VOCAB, 0xA5, 0x3C, 8, 1, 0, 0, 0, 0, "keep");
}

static void mirror_forward_token(int tok, int sig, int seg, int t, fixed_t *logits) {
    fixed_t x[M_D], h[M_D], qkv[3 * M_D], att[M_D], tmp[4 * M_D], y[M_D];
    char name[64];
    pre_state_t pre;
    snapshot_pre(&pre, t);   /* the K/V memory this token may read, before it stores anything */
    g_tok_degenerate = 0;
    for (int i = 0; i < M_D; i++) x[i] = tok_emb[tok * M_D + i] + sig_emb[sig * M_D + i] + seg_emb[seg * M_D + i];
    for (int it = 0; it < M_LOOP; it++) {
        int l = it % M_L;
        ln_info_t info;
        capture_layernorm(x, LN1_W[l], LN1_B[l], M_D);
        mirror_layernorm(x, LN1_W[l], LN1_B[l], h, M_D, &info);
        g_tok_degenerate |= info.degenerate;
        mirror_bitlinear(0, h, M_D, 3 * M_D, QKV_W[l], QKV_W_BETA[l], QKV_B[l], 0, NULL, qkv);
        fixed_t *q = qkv, *k = qkv + M_D, *v = qkv + 2 * M_D;
        int slot = t % M_W;
        memcpy(m_kring[it][slot], k, sizeof(fixed_t) * M_D);
        memcpy(m_vring[it][slot], v, sizeof(fixed_t) * M_D);
        if (t == 0) { memcpy(m_kop[it], k, sizeof(fixed_t) * M_D); memcpy(m_vop[it], v, sizeof(fixed_t) * M_D); }
        int j0 = t - M_W + 1; if (j0 < 0) j0 = 0;
        int use_op = j0 > 0;
        int nk = 0;
        const fixed_t *kk[M_W + 1], *vv[M_W + 1];
        if (use_op) { kk[nk] = m_kop[it]; vv[nk] = m_vop[it]; nk++; }
        for (int j = j0; j <= t; j++) { kk[nk] = m_kring[it][j % M_W]; vv[nk] = m_vring[it][j % M_W]; nk++; }
        mirror_attention(q, kk, vv, nk, att, 1);
        if (g_f5) {
            /* the sampler, plus every (t, it) of the first run across the 5 -> 6 crossing and the first wrap */
            int hit = sample(&smp_attn);
            if (hit || (g_trace_case == 0 && t >= M_W - 1 && t <= 2 * M_W)) {
                snprintf(name, sizeof name, "attn/t%ld_%d", trace_token_index, it);
                attn_vec(name, it, t, 0, q, k, v, use_op ? pre.kop[it] : NULL, use_op ? pre.vop[it] : NULL, pre.k[it], pre.v[it], att);
            }
        }
        mirror_bitlinear(1, att, M_D, M_D, PROJ_W[l], PROJ_W_BETA[l], PROJ_B[l], 0, x, y);
        capture_layernorm(x, LN2_W[l], LN2_B[l], M_D);
        mirror_layernorm(x, LN2_W[l], LN2_B[l], h, M_D, &info);
        g_tok_degenerate |= info.degenerate;
        mirror_bitlinear(2, h, M_D, 4 * M_D, FC1_W[l], FC1_W_BETA[l], FC1_B[l], 1, NULL, tmp);
        mirror_bitlinear(3, tmp, 4 * M_D, M_D, FC2_W[l], FC2_W_BETA[l], FC2_B[l], 0, x, y);
    }
    ln_info_t info;
    capture_layernorm(x, lnf_w, lnf_b, M_D);
    mirror_layernorm(x, lnf_w, lnf_b, h, M_D, &info);
    g_tok_degenerate |= info.degenerate;
    mirror_bitlinear(4, h, M_D, M_VOCAB, head_w, head_w_beta, NULL, 0, NULL, logits);
    g_run_degenerate |= g_tok_degenerate;   /* the run's LN_DEGENERATE flag, needed at every phase */
    if (g_f5) {
        for (int i = 0; i < M_VOCAB; i++) g_chk = fold_logit(g_chk, logits[i]);
        /* the first 14 tokens of the first run, every run's first token, every 37th token, the last position */
        if (trace_token_index < 14 || t == 0 || trace_token_index % 37 == 0 || t == 3 * 64) {
            snprintf(name, sizeof name, "token/t%ld", trace_token_index);
            token_vec(name, tok, sig, seg, t, 0, g_tok_degenerate, &pre, logits, x);
        }
    }
}

/* One token through both the pinned forward_token and the mirror. */
static void lockstep_token(int tok, int sig, int seg, int t, fixed_t *logits) {
    fixed_t ref[M_VOCAB];
    forward_token(tok, sig, seg, t, ref);
    mirror_forward_token(tok, sig, seg, t, logits);
    if (memcmp(ref, logits, sizeof ref) != 0) die("mirror logits diverged from forward_token() at token %ld", trace_token_index);
    trace_token_index++;
}

static uint64_t lockstep_run_op(int op_tok, uint64_t a, uint64_t b, int n) {
    fixed_t logits[M_VOCAB];
    uint64_t r = 0;
    g_chk = 0;
    g_run_degenerate = 0;
    lockstep_token(op_tok, M_SIG_NONE, SEG_OP, 0, logits);
    for (int i = 0; i < n; i++) {
        lockstep_token(BIT0 + (int)((a >> i) & 1), sig_of(i), SEG_A, 1 + 3 * i, logits);
        lockstep_token(BIT0 + (int)((b >> i) & 1), sig_of(i), SEG_B, 2 + 3 * i, logits);
        int bit = logits[BIT1] > logits[BIT0];
        r |= (uint64_t)bit << i;
        lockstep_token(BIT0 + bit, sig_of(i), SEG_R, 3 + 3 * i, logits);
    }
    uint64_t ref = run_op(op_tok, a, b, n);
    if (ref != r) die("mirror run diverged from run_op() (op %d)", op_tok);
    return r;
}

typedef struct { int op; uint64_t a, b; int n; } trace_case_t;
static const trace_case_t TRACE[] = {
    {3, 0xA5, 0x3C, 8},                 /* add */
    {0, 0xF0F0, 0x3C3C, 16},            /* and */
    {1, 0x0102, 0x8001, 16},            /* or */
    {2, 0xFFFF, 0x5A5A, 16},            /* xor */
    {4, 0x00, 0x01, 8},                 /* sub, borrow chain */
    {3, 0xFFFFFFFFFFFFFFFFULL, 0x1, 64}, /* add, full 64-bit carry chain */
};

typedef struct { char name[32]; int op_tok; uint64_t a, b; int n; uint64_t r, chk; long tokens; int degenerate; } run_rec_t;

static void trace_vectors(void) {
    run_rec_t runs[sizeof TRACE / sizeof TRACE[0]];
    for (size_t c = 0; c < sizeof TRACE / sizeof TRACE[0]; c++) {
        const trace_case_t *tc = &TRACE[c];
        const long first_token = trace_token_index;
        g_trace_case = (long)c;
        uint64_t mask = tc->n == 64 ? ~0ULL : ((1ULL << tc->n) - 1);
        uint64_t expect;
        switch (tc->op) {
            case 0: expect = tc->a & tc->b; break;
            case 1: expect = tc->a | tc->b; break;
            case 2: expect = tc->a ^ tc->b; break;
            case 3: expect = tc->a + tc->b; break;
            default: expect = tc->a - tc->b; break;
        }
        uint64_t r = lockstep_run_op(M_OP_IDS[tc->op], tc->a, tc->b, tc->n);
        if (r != (expect & mask)) die("trace op %s gave %" PRIx64 " expected %" PRIx64 " (the model is expected to be exact on these cases)", M_OP_NAMES[tc->op], r, expect & mask);
        run_rec_t *rr = &runs[c];
        snprintf(rr->name, sizeof rr->name, "run/op%d_n%d", tc->op, tc->n);
        rr->op_tok = M_OP_IDS[tc->op]; rr->a = tc->a; rr->b = tc->b; rr->n = tc->n; rr->r = r;
        rr->chk = g_chk; rr->tokens = trace_token_index - first_token; rr->degenerate = g_run_degenerate;
        if (rr->tokens != 3L * tc->n + 1) die("run %zu completed %ld tokens", c, rr->tokens);
    }
    /* the six streams back to back, as run_op leaves the rings: the odd ones
     * on the ring the previous stream left, the even ones on a poisoned ring */
    if (g_f5) for (size_t c = 0; c < sizeof TRACE / sizeof TRACE[0]; c++) {
        const run_rec_t *rr = &runs[c];
        run_vec(rr->name, rr->op_tok, rr->a, rr->b, rr->n, 0, rr->r, rr->tokens, rr->chk, rr->degenerate, c % 2 == 0 ? "poison" : "keep");
    }
}

/* phase is the gate level the vectors are for: 4 emits the F4 kinds, 5 and
 * above add attention, token and run.  The body is a function of the level
 * alone, so an F6 file is byte for byte an F5 file under an F6 header. */
static int cmd_engine(const char *tag, const char *path, int phase) {
    /* the header buffer is written at the end, once the count is known */
    char tmp_path[4096];
    snprintf(tmp_path, sizeof tmp_path, "%s.body", path);
    g_f5 = phase >= 5;
    out = fopen(tmp_path, "w");
    if (!out) die("cannot write %s", tmp_path);
    directed_lane_vectors();
    directed_round_vectors();
    directed_ln_vectors();
    directed_quant_vectors();
    directed_matvec_vectors();
    if (g_f5) directed_attn_vectors();
    trace_vectors();
    if (g_f5) directed_f5_faults();
    if (fclose(out) != 0) die("write error on %s", tmp_path);
    FILE *body = fopen(tmp_path, "r");
    FILE *final = fopen(path, "w");
    if (!body || !final) die("cannot finish %s", path);
    fprintf(final, "%s_VECTORS count=%ld model=%s attn_scale=%016" PRIx64 " eps=%016" PRIx64 " tokens=%ld\n",
            tag, vector_count, "int-bitgpt-alu-d32-relu-s1337-v1", (uint64_t)ATTN_SCALE, (uint64_t)EPS, trace_token_index);
    char buf[65536];
    size_t nread;
    while ((nread = fread(buf, 1, sizeof buf, body)) > 0) if (fwrite(buf, 1, nread, final) != nread) die("write error on %s", path);
    fclose(body);
    if (fclose(final) != 0) die("write error on %s", path);
    remove(tmp_path);
    printf("%s_VECTORS_WRITTEN count=%ld tokens=%ld path=%s\n", tag, vector_count, trace_token_index, path);
    return 0;
}

/* The ternary sections of the pack_model image (IMAGE.md: 448-byte header,
 * payload tensors in this order, layers consecutive) repacked with
 * pack_ternary() and compared word for word, so the weight words the matvec
 * vectors carry are the image's own. */
static int cmd_pack_check(const char *image_path) {
    enum { HEADER_BYTES = 448, IMAGE_BYTES = 27312 };
    static uint8_t image[IMAGE_BYTES + 1];
    FILE *f = fopen(image_path, "rb");
    if (!f) die("cannot read %s", image_path);
    size_t n = fread(image, 1, sizeof image, f);
    fclose(f);
    if (n != IMAGE_BYTES) die("%s is %zu bytes, the image is %d", image_path, n, IMAGE_BYTES);
    /* the per-layer tensors are separate arrays behind pointer tables */
    struct { const char *name; long per_layer; int layers; } tensors[] = {
        { "QKV_W", 3 * M_D * M_D, M_L }, { "PROJ_W", M_D * M_D, M_L }, { "FC1_W", 4 * M_D * M_D, M_L },
        { "FC2_W", M_D * 4 * M_D, M_L }, { "HEAD_W", M_VOCAB * M_D, 1 },
    };
    long word = 0;
    for (size_t t = 0; t < sizeof tensors / sizeof tensors[0]; t++) {
        for (int l = 0; l < tensors[t].layers; l++) {
            static uint64_t words[4 * M_D * M_D / 32];
            const int8_t *p = t == 0 ? QKV_W[l] : t == 1 ? PROJ_W[l] : t == 2 ? FC1_W[l] : t == 3 ? FC2_W[l] : head_w;
            pack_ternary(p, tensors[t].per_layer, words);
            for (long w = 0; w < tensors[t].per_layer / 32; w++, word++) {
                uint64_t image_word = 0;
                for (int b = 0; b < 8; b++) image_word |= (uint64_t)image[HEADER_BYTES + word * 8 + b] << (8 * b);
                if (image_word != words[w]) die("packing differs from the image at %s layer %d word %ld", tensors[t].name, l, w);
            }
        }
    }
    if (word != 1169) die("ternary section is %ld words, expected 1169", word);
    printf("PACK_CHECK=PASS words=%ld image_bytes=%d path=%s\n", word, IMAGE_BYTES, image_path);
    return 0;
}

/* ==================================================================== *
 * F6: the host link transcript
 *
 * cmd_f6_protocol() writes protocol_vectors.txt: for every case, the
 * exact bytes the host puts on the wire and the exact bytes the device
 * owes back.  No expectation is typed by hand.  Every reply comes out
 * of pv_dev_frame(), a reference device that implements PROTOCOL.md
 * section 9's eight-step validation precedence literally, so the state
 * matrix (PROTOCOL.md:668-686), the ERR detail and run_id tables
 * (:490-498, :373-378), the replay slot (:770-856), the ABORT target
 * table (:873-880) and the canonical STATUS_REP fields (:411-438) are
 * one model rather than 123 hand-written guesses.
 *
 * The ?? convention.  A token on a tx or rx line is either two hex
 * digits -- one byte exactly as it goes on the wire, SLIP-escaped --
 * or "??", one byte of the decoded frame whose value cannot be known
 * before the run.  Only three fields are ever unknown: a RESULT's
 * eight cycles bytes (:450-484), a RUNNING STATUS_REP's four token
 * index bytes (:411-413) and a BUSY's four token index bytes (:314);
 * the two CRC bytes of any frame that carries one are unknown with it.
 * A consumer SLIP-decodes the wire bytes and compares the decoded
 * frame against the line read the same way, so each "??" matches
 * exactly one decoded byte and never two wire bytes.  tx lines never
 * carry "??".  The run record that precedes such a RESULT names the
 * bounds the unknown cycles must land in.
 *
 * Grammar extensions beyond the five line kinds, both used only by
 * group j: "tx -" is a case that puts nothing on the wire and carries
 * its whole content in the citation comment, and such a case has no
 * wait line.
 * ==================================================================== */

enum { PV_END = 0xC0, PV_ESC = 0xDB, PV_ESC_END = 0xDC, PV_ESC_ESC = 0xDD };

enum {
    PV_IMAGE_BYTES = 27312,        /* IMAGE.md, image_identity.json */
    PV_MAX_CHUNK   = 246,          /* PROTOCOL.md:301 -- LEN 250 minus the 4 offset bytes */
    PV_DIVISOR     = 434,          /* 50 MHz / 115200 baud, rounded */
    PV_CLOCK_HZ    = 50000000,
    PV_BAUD        = 115200,
    PV_BYTE_CYCLES = 10 * PV_DIVISOR,  /* start + 8 data + stop, one divisor each */
    PV_WAIT_BYTES  = 20,               /* the silence a "rx -" case waits out */
    PV_VER_MAJOR   = 1,
    PV_VER_MINOR   = 0
};

/* host TYPE codes (PROTOCOL.md:296-303) */
enum { H_HELLO = 0x01, H_MODEL_BEGIN = 0x02, H_MODEL_CHUNK = 0x03, H_MODEL_END = 0x04,
       H_RUN = 0x05, H_STATUS = 0x06, H_RESET = 0x07, H_ABORT = 0x08 };
/* device TYPE codes (PROTOCOL.md:309-314) */
enum { D_HELLO_ACK = 0x81, D_ACK = 0x82, D_RESULT = 0x83, D_STATUS_REP = 0x84,
       D_ERR = 0x85, D_BUSY = 0x86 };
/* error codes (PROTOCOL.md:1101-1118) */
enum { E_VERSION = 0x01, E_BAD_TYPE = 0x02, E_BAD_LENGTH = 0x03, E_BAD_STATE = 0x04,
       E_BAD_OFFSET = 0x05, E_IMAGE_LENGTH = 0x06, E_IMAGE_HASH = 0x07, E_FINGERPRINT = 0x08,
       E_BAD_OP = 0x09, E_BAD_WIDTH = 0x0A, E_OPERAND_RANGE = 0x0B, E_NO_RUN = 0x0C,
       E_INTERNAL = 0x0D, E_IMAGE_IDENTITY = 0x0E, E_RUN_ENDED = 0x0F, E_RUN_ID_REUSE = 0x10,
       E_NOT_NEGOTIATED = 0x11, E_BAD_RUN_ID = 0x12 };
/* states (PROTOCOL.md:282-288) and slot outcomes (PROTOCOL.md:389-400) */
enum { ST_IDLE = 0, ST_LOADING = 1, ST_READY = 2, ST_RUNNING = 3, ST_FAULT = 4 };
enum { OUT_EMPTY = 0, OUT_PENDING = 1, OUT_RESULT = 2, OUT_ERR_INTERNAL = 3, OUT_ABORTED = 4 };

static const char *const PV_STATE_NAME[5] = { "IDLE", "LOADING", "READY", "RUNNING", "FAULT" };

/* ---- CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, no final
 * XOR, over TYPE|SEQ|LEN|PAYLOAD before escaping (PROTOCOL.md:117-119) ---- */
static uint16_t pv_crc16(const uint8_t *p, long n) {
    uint16_t c = 0xFFFF;
    for (long i = 0; i < n; i++) {
        c ^= (uint16_t)((uint16_t)p[i] << 8);
        for (int b = 0; b < 8; b++)
            c = (uint16_t)((c & 0x8000u) ? (uint16_t)((uint16_t)(c << 1) ^ 0x1021u) : (uint16_t)(c << 1));
    }
    return c;
}

/* ---- SHA-256 ---- */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; int n; } pv_sha_t;

static const uint32_t PV_SHA_K[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static uint32_t pv_ror(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }

static void pv_sha_block(pv_sha_t *s, const uint8_t *p) {
    uint32_t w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = pv_ror(w[i-15], 7) ^ pv_ror(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = pv_ror(w[i-2], 17) ^ pv_ror(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = pv_ror(e, 6) ^ pv_ror(e, 11) ^ pv_ror(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + PV_SHA_K[i] + w[i];
        uint32_t S0 = pv_ror(a, 2) ^ pv_ror(a, 13) ^ pv_ror(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void pv_sha_init(pv_sha_t *s) {
    static const uint32_t iv[8] = { 0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
                                    0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u };
    memcpy(s->h, iv, sizeof iv); s->len = 0; s->n = 0;
}

static void pv_sha_update(pv_sha_t *s, const uint8_t *p, long n) {
    s->len += (uint64_t)n;
    while (n > 0) {
        int take = 64 - s->n; if (take > n) take = (int)n;
        memcpy(s->buf + s->n, p, (size_t)take);
        s->n += take; p += take; n -= take;
        if (s->n == 64) { pv_sha_block(s, s->buf); s->n = 0; }
    }
}

static void pv_sha_final(pv_sha_t *s, uint8_t out[32]) {
    static const uint8_t pad[64] = { 0x80 };
    uint64_t bits = s->len * 8;
    int padlen = s->n < 56 ? 56 - s->n : 120 - s->n;
    pv_sha_update(s, pad, padlen);
    uint8_t tail[8];
    for (int i = 0; i < 8; i++) tail[i] = (uint8_t)(bits >> (56 - 8 * i));
    pv_sha_update(s, tail, 8);
    for (int i = 0; i < 8; i++) {
        out[4*i]   = (uint8_t)(s->h[i] >> 24); out[4*i+1] = (uint8_t)(s->h[i] >> 16);
        out[4*i+2] = (uint8_t)(s->h[i] >> 8);  out[4*i+3] = (uint8_t)s->h[i];
    }
}

static void pv_sha256(const uint8_t *p, long n, uint8_t out[32]) {
    pv_sha_t s; pv_sha_init(&s); pv_sha_update(&s, p, n); pv_sha_final(&s, out);
}

/* ---- frames: decoded bytes plus a per-byte "unknown" mask ---- */
enum { PV_FRAME_MAX = 768 };
typedef struct { uint8_t b[PV_FRAME_MAX]; uint8_t w[PV_FRAME_MAX]; int n; } pvframe_t;

static void pv_frame(pvframe_t *f, uint8_t type, uint8_t seq,
                     const uint8_t *payload, const uint8_t *wild, int len) {
    memset(f, 0, sizeof *f);
    f->b[0] = type; f->b[1] = seq;
    f->b[2] = (uint8_t)(len >> 8); f->b[3] = (uint8_t)len;
    int any = 0;
    for (int i = 0; i < len; i++) {
        f->b[4 + i] = payload ? payload[i] : 0;
        if (wild && wild[i]) { f->w[4 + i] = 1; f->b[4 + i] = 0; any = 1; }
    }
    if (any) { f->w[4 + len] = f->w[5 + len] = 1; }
    else {
        uint16_t c = pv_crc16(f->b, 4 + len);
        f->b[4 + len] = (uint8_t)(c >> 8); f->b[5 + len] = (uint8_t)c;
    }
    f->n = 6 + len;
}

static void pv_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void pv_put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - 8 * i)); }
static uint32_t pv_get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint64_t pv_get64(const uint8_t *p) {
    uint64_t v = 0; for (int i = 0; i < 8; i++) v = (v << 8) | p[i]; return v;
}

/* ---- device constants (MEMORY.md's constants section, image_identity.json) ---- */
static const char PV_MODEL_ID[] = "int-bitgpt-alu-d32-relu-s1337-v1";
static const char PV_IMAGE_SHA_HEX[] = "a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b";
static const char PV_FINGERPRINT_HEX[] = "85a1925897161e9b";
static uint8_t pv_image[PV_IMAGE_BYTES + 1];
static uint8_t pv_pinned_sha[32];
static uint8_t pv_fingerprint[8];
static uint8_t pv_build_id[8];

/* ---- the reference device ---- */
typedef struct {
    int state;
    int negotiated;
    int model_loaded;
    uint32_t declared_len;
    uint8_t declared_sha[32];
    uint32_t received;              /* bytes received == the expected next offset */
    int outcome;
    uint8_t key[22];                /* the accepted RUN's 22 payload bytes (PROTOCOL.md:770-774) */
    uint8_t run_seq;
    uint8_t term[27];               /* the stored terminal payload */
    uint8_t term_w[27];
    int term_n;
    uint8_t term_type;
} pvdev_t;

static void pv_dev_power_on(pvdev_t *d) { memset(d, 0, sizeof *d); d->state = ST_IDLE; }

/* the slot is emptied entirely by RESET and by any MODEL_BEGIN that discards
 * the model (PROTOCOL.md:854-857) */
static void pv_slot_empty(pvdev_t *d) {
    memset(d->key, 0, sizeof d->key);
    d->outcome = OUT_EMPTY; d->run_seq = 0; d->term_n = 0; d->term_type = 0;
    memset(d->term, 0, sizeof d->term); memset(d->term_w, 0, sizeof d->term_w);
}

static void pv_ack(pvframe_t *f, uint8_t seq) { pv_frame(f, D_ACK, seq, NULL, NULL, 0); }

static void pv_err(pvframe_t *f, uint8_t seq, uint8_t code, uint16_t detail, uint32_t run_id) {
    uint8_t p[7];
    p[0] = code; p[1] = (uint8_t)(detail >> 8); p[2] = (uint8_t)detail;
    pv_put32(p + 3, run_id);
    pv_frame(f, D_ERR, seq, p, NULL, 7);
}

/* BUSY carries the token index of the operation in progress (PROTOCOL.md:314) */
static void pv_busy(pvframe_t *f, uint8_t seq) {
    uint8_t p[4] = {0,0,0,0}, w[4] = {1,1,1,1};
    pv_frame(f, D_BUSY, seq, p, w, 4);
}

/* HELLO_ACK, 64 bytes (PROTOCOL.md:309, :580-616) */
static void pv_hello_ack(pvframe_t *f, uint8_t seq) {
    uint8_t p[64];
    memset(p, 0, sizeof p);
    p[0] = PV_VER_MAJOR;
    p[1] = PV_VER_MINOR;
    memcpy(p + 2, pv_build_id, 8);
    memcpy(p + 10, pv_fingerprint, 8);
    pv_put32(p + 18, PV_IMAGE_BYTES);
    memcpy(p + 22, pv_pinned_sha, 32);
    p[54] = (uint8_t)(PV_MAX_CHUNK >> 8); p[55] = (uint8_t)PV_MAX_CHUNK;
    pv_put32(p + 56, (uint32_t)PV_CLOCK_HZ);
    pv_put32(p + 60, (uint32_t)PV_BAUD);
    pv_frame(f, D_HELLO_ACK, seq, p, NULL, 64);
}

/* STATUS_REP, 47 bytes, canonical in every field (PROTOCOL.md:311, :411-438) */
static void pv_status_rep(const pvdev_t *d, pvframe_t *f, uint8_t seq) {
    uint8_t p[47], w[47];
    memset(p, 0, sizeof p); memset(w, 0, sizeof w);
    int loaded = (d->state == ST_READY || d->state == ST_RUNNING || d->state == ST_FAULT) && d->model_loaded;
    p[0] = (uint8_t)d->state;
    p[1] = (uint8_t)(loaded ? 1 : 0);
    if (d->state == ST_LOADING) pv_put32(p + 2, d->received);
    else if (loaded) pv_put32(p + 2, PV_IMAGE_BYTES);
    if (loaded) memcpy(p + 6, pv_pinned_sha, 32);
    if (d->outcome == OUT_PENDING) { w[38] = w[39] = w[40] = w[41] = 1; }
    if (d->outcome != OUT_EMPTY) pv_put32(p + 42, pv_get32(d->key));
    p[46] = (uint8_t)d->outcome;
    pv_frame(f, D_STATUS_REP, seq, p, w, 47);
}

/* the stored terminal response, replayed under the repeat's SEQ, with
 * REPLAYED set for a RESULT (PROTOCOL.md:320, :835-840, :812-820) */
static void pv_replay(const pvdev_t *d, pvframe_t *f, uint8_t seq) {
    uint8_t p[27], w[27];
    memcpy(p, d->term, (size_t)d->term_n);
    memcpy(w, d->term_w, (size_t)d->term_n);
    if (d->term_type == D_RESULT) p[6] |= 0x01;
    pv_frame(f, d->term_type, seq, p, w, d->term_n);
}

/* the RUN operands this transcript uses, run through the pinned model once so
 * that result and LN_DEGENERATE come from the oracle rather than from a table */
typedef struct { uint8_t op; int width; uint64_t a, b, r; int degenerate; long tokens; } pvrun_t;
static pvrun_t pv_runs[8];
static int pv_nruns;

static const pvrun_t *pv_run_find(uint8_t op, int width, uint64_t a, uint64_t b) {
    for (int i = 0; i < pv_nruns; i++)
        if (pv_runs[i].op == op && pv_runs[i].width == width && pv_runs[i].a == a && pv_runs[i].b == b)
            return &pv_runs[i];
    return NULL;
}

/* the terminal RESULT of the accepted RUN in the slot (PROTOCOL.md:310, :328-341) */
static void pv_dev_complete(pvdev_t *d, pvframe_t *f) {
    if (d->state != ST_RUNNING || d->outcome != OUT_PENDING) die("f6: complete with no operation running");
    uint8_t op = d->key[4];
    int width = d->key[5];
    uint64_t a = pv_get64(d->key + 6), b = pv_get64(d->key + 14);
    const pvrun_t *ri = pv_run_find(op, width, a, b);
    if (!ri) die("f6: no oracle run for op %02x width %d", op, width);
    uint8_t p[27], w[27];
    memset(p, 0, sizeof p); memset(w, 0, sizeof w);
    memcpy(p, d->key, 4);                 /* run_id */
    p[4] = op; p[5] = (uint8_t)width;
    p[6] = (uint8_t)(ri->degenerate ? 0x02 : 0x00);
    pv_put64(p + 7, ri->r);
    pv_put32(p + 15, (uint32_t)ri->tokens);
    for (int i = 19; i < 27; i++) w[i] = 1;      /* cycles: unknown before the run */
    memcpy(d->term, p, 27); memcpy(d->term_w, w, 27);
    d->term_n = 27; d->term_type = D_RESULT;
    d->outcome = OUT_RESULT;
    d->state = ST_READY;
    pv_frame(f, D_RESULT, d->run_seq, p, w, 27);
}

/* ---- one decoded frame through the eight-step precedence (PROTOCOL.md:1126-1142) ---- */
static int pv_dev_frame(pvdev_t *d, const uint8_t *f, int n, pvframe_t *reply) {
    uint8_t type = f[0], seq = f[1];
    int len = (int)f[2] << 8 | f[3];
    const uint8_t *p = f + 4;
    (void)n;

    /* 2. ERR_BAD_TYPE */
    if (type < H_HELLO || type > H_ABORT) { pv_err(reply, seq, E_BAD_TYPE, type, 0); return 1; }

    /* 3. ERR_BAD_LENGTH -- detail is the LEN actually received (PROTOCOL.md:492) */
    int ok;
    switch (type) {
        case H_HELLO:       ok = len == 2; break;
        case H_MODEL_BEGIN: ok = len == 36; break;
        case H_MODEL_CHUNK: ok = len >= 5 && len <= 250; break;
        case H_MODEL_END:   ok = len == 0; break;
        case H_RUN:         ok = len == 22; break;
        case H_STATUS:      ok = len == 0; break;
        case H_RESET:       ok = len == 0; break;
        default:            ok = len == 4; break;      /* ABORT */
    }
    if (!ok) { pv_err(reply, seq, E_BAD_LENGTH, (uint16_t)len, 0); return 1; }

    /* 4. ERR_VERSION, then ERR_NOT_NEGOTIATED.  HELLO's own reply is uniform
     * across all five states (PROTOCOL.md:670-671), and the latch follows the
     * major comparison either way (PROTOCOL.md:1497-1501). */
    if (type == H_HELLO) {
        if (p[0] != PV_VER_MAJOR) { d->negotiated = 0; pv_err(reply, seq, E_VERSION, 0, 0); return 1; }
        d->negotiated = 1;
        pv_hello_ack(reply, seq);
        return 1;
    }
    if (!d->negotiated && type != H_STATUS && type != H_RESET) {
        pv_err(reply, seq, E_NOT_NEGOTIATED, 0, 0); return 1;
    }

    /* 5. ERR_BAD_RUN_ID, then transaction identity, for the two commands that
     * name a transaction (PROTOCOL.md:1131-1136) */
    if (type == H_RUN || type == H_ABORT) {
        uint32_t target = pv_get32(p);
        if (target == 0) { pv_err(reply, seq, E_BAD_RUN_ID, 0, 0); return 1; }
        uint32_t key_id = pv_get32(d->key);
        int held = d->outcome != OUT_EMPTY && target == key_id;
        if (type == H_RUN) {
            if (held) {
                if (memcmp(p, d->key, 22) != 0) {      /* PROTOCOL.md:779-784 */
                    pv_err(reply, seq, E_RUN_ID_REUSE, 0, key_id); return 1;
                }
                switch (d->outcome) {                  /* PROTOCOL.md:835-840 */
                    case OUT_PENDING:      pv_ack(reply, seq); return 1;
                    case OUT_ABORTED:      pv_ack(reply, seq); return 1;
                    default:               pv_replay(d, reply, seq); return 1;
                }
            }
        } else {                                       /* ABORT target table, PROTOCOL.md:873-878 */
            if (held && d->state == ST_RUNNING && d->outcome == OUT_PENDING) {
                d->outcome = OUT_ABORTED;              /* no terminal response */
                d->state = ST_READY;
                pv_ack(reply, seq); return 1;
            }
            if (held && d->outcome == OUT_ABORTED) { pv_ack(reply, seq); return 1; }
            if (held) { pv_err(reply, seq, E_RUN_ENDED, 0, key_id); return 1; }
            pv_err(reply, seq, E_NO_RUN, 0, 0); return 1;
        }
    }

    /* 6. ERR_BAD_STATE, of which BUSY is the RUNNING case (PROTOCOL.md:1137) */
    if (d->state == ST_RUNNING) {
        if (type == H_MODEL_BEGIN || type == H_MODEL_CHUNK || type == H_MODEL_END || type == H_RUN) {
            pv_busy(reply, seq); return 1;
        }
    }
    if (type == H_MODEL_BEGIN && d->state == ST_FAULT) { pv_err(reply, seq, E_BAD_STATE, 0, 0); return 1; }
    if (type == H_MODEL_CHUNK && d->state != ST_LOADING) { pv_err(reply, seq, E_BAD_STATE, 0, 0); return 1; }
    if (type == H_MODEL_END && d->state != ST_LOADING && d->state != ST_READY) {
        pv_err(reply, seq, E_BAD_STATE, 0, 0); return 1;
    }
    if (type == H_RUN && d->state != ST_READY) { pv_err(reply, seq, E_BAD_STATE, 0, 0); return 1; }

    /* 7. payload validation, in field order (PROTOCOL.md:1138-1141) */
    switch (type) {
    case H_STATUS:
        pv_status_rep(d, reply, seq);
        return 1;
    case H_RESET:                                      /* PROTOCOL.md:673, :1497-1501 */
        d->state = ST_IDLE; d->negotiated = 0; d->model_loaded = 0;
        d->received = 0; d->declared_len = 0;
        memset(d->declared_sha, 0, sizeof d->declared_sha);
        pv_slot_empty(d);
        pv_ack(reply, seq);
        return 1;
    case H_MODEL_BEGIN: {                              /* PROTOCOL.md:963-978 */
        uint32_t declared = pv_get32(p);
        if (declared != PV_IMAGE_BYTES) { pv_err(reply, seq, E_IMAGE_IDENTITY, 0, 0); return 1; }
        if (d->state == ST_READY) { d->model_loaded = 0; pv_slot_empty(d); }
        d->state = ST_LOADING; d->received = 0; d->declared_len = declared;
        memcpy(d->declared_sha, p + 4, 32);
        pv_ack(reply, seq);
        return 1;
    }
    case H_MODEL_CHUNK: {                              /* PROTOCOL.md:996-1011, :1247-1266 */
        uint32_t offset = pv_get32(p);
        int data_len = len - 4;
        const uint8_t *data = p + 4;
        if (offset > d->received) {
            pv_err(reply, seq, E_BAD_OFFSET, (uint16_t)(d->received & 0xFFFFu), 0); return 1;
        }
        if (offset < d->received) {                    /* a retransmission */
            if ((uint64_t)offset + (uint64_t)data_len > (uint64_t)d->received) {
                pv_err(reply, seq, E_BAD_OFFSET, (uint16_t)(d->received & 0xFFFFu), 0); return 1;
            }
            if (memcmp(pv_image + offset, data, (size_t)data_len) != 0) {
                pv_err(reply, seq, E_BAD_OFFSET, (uint16_t)(d->received & 0xFFFFu), 0); return 1;
            }
            pv_ack(reply, seq); return 1;              /* advance nothing, absorb nothing */
        }
        if ((uint64_t)offset + (uint64_t)data_len > (uint64_t)PV_IMAGE_BYTES) {
            d->state = ST_IDLE; d->received = 0; d->model_loaded = 0;
            pv_err(reply, seq, E_IMAGE_LENGTH, 0, 0); return 1;
        }
        d->received = offset + (uint32_t)data_len;
        pv_ack(reply, seq);
        return 1;
    }
    case H_MODEL_END: {                                /* PROTOCOL.md:1027-1035, :1244 */
        if (d->state == ST_READY) { pv_ack(reply, seq); return 1; }
        uint8_t code = 0;
        if (d->received != d->declared_len) code = E_IMAGE_LENGTH;
        else if (d->declared_len != PV_IMAGE_BYTES) code = E_IMAGE_IDENTITY;
        else if (memcmp(pv_image + 96, pv_fingerprint, 8) != 0) code = E_FINGERPRINT;
        else {
            uint8_t got[32];
            pv_sha256(pv_image, PV_IMAGE_BYTES, got);
            if (memcmp(got, d->declared_sha, 32) != 0) code = E_IMAGE_HASH;
            else if (memcmp(got, pv_pinned_sha, 32) != 0) code = E_IMAGE_IDENTITY;
        }
        if (code) {
            d->state = ST_IDLE; d->received = 0; d->model_loaded = 0; d->declared_len = 0;
            pv_err(reply, seq, code, 0, 0); return 1;
        }
        d->state = ST_READY; d->model_loaded = 1;
        pv_ack(reply, seq);
        return 1;
    }
    case H_RUN: {                                      /* PROTOCOL.md:242-278 */
        uint8_t op = p[4];
        int width = p[5];
        uint64_t a = pv_get64(p + 6), b = pv_get64(p + 14);
        if (op < 0x20 || op > 0x24) { pv_err(reply, seq, E_BAD_OP, op, 0); return 1; }
        if (width < 1 || width > 64) { pv_err(reply, seq, E_BAD_WIDTH, (uint16_t)width, 0); return 1; }
        uint64_t mask = width == 64 ? ~0ULL : ((1ULL << width) - 1);
        if ((a & ~mask) || (b & ~mask)) { pv_err(reply, seq, E_OPERAND_RANGE, 0, 0); return 1; }
        memcpy(d->key, p, 22);
        d->run_seq = seq;
        d->outcome = OUT_PENDING;
        d->state = ST_RUNNING;
        d->term_n = 0; d->term_type = 0;
        pv_ack(reply, seq);
        return 1;
    }
    default:
        die("f6: unhandled type %02x", type);
    }
    return 0;
}

/* ---- SLIP and well-formedness (PROTOCOL.md:100-119, :1183-1190) ---- */

/* one END-delimited segment: unescape and check the seven discard rules.
 * Returns 1 and fills out[] with the decoded frame, or 0 to discard. */
static int pv_wellformed(const uint8_t *seg, int n, uint8_t *out, int *outn) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        uint8_t v = seg[i];
        if (v == PV_ESC) {
            if (i + 1 >= n) return 0;                                  /* ESC before END */
            uint8_t e = seg[++i];
            if (e == PV_ESC_END) v = PV_END;
            else if (e == PV_ESC_ESC) v = PV_ESC;
            else return 0;                                             /* bad escape */
        }
        if (m >= 257) return 0;                                        /* over 256 bytes */
        out[m++] = v;
    }
    if (m > 256) return 0;
    if (m < 6) return 0;                                               /* truncated / LEN inconsistent */
    int len = (int)out[2] << 8 | out[3];
    if (len > 250) return 0;
    if (m != 6 + len) return 0;
    uint16_t want = (uint16_t)((uint16_t)out[4 + len] << 8 | out[5 + len]);
    if (pv_crc16(out, 4 + len) != want) return 0;
    *outn = m;
    return 1;
}

/* a whole wire buffer: leading and repeated ENDs are legal, an empty frame is
 * ignored (PROTOCOL.md:106-107).  At most one reply may result. */
static int pv_dev_wire(pvdev_t *d, const uint8_t *wire, int wn, pvframe_t *reply) {
    int replies = 0, start = 0;
    for (int i = 0; i < wn; i++) {
        if (wire[i] != PV_END) continue;
        int seglen = i - start;
        if (seglen > 0) {
            uint8_t buf[PV_FRAME_MAX]; int m = 0;
            if (pv_wellformed(wire + start, seglen, buf, &m)) {
                if (replies) die("f6: two replies from one wire buffer");
                replies += pv_dev_frame(d, buf, m, reply);
            }
        }
        start = i + 1;
    }
    if (start != wn) die("f6: wire buffer does not end with END");
    return replies;
}

/* ---- transcript emission ---- */
static FILE *pv_out;
static char pv_buf[1 << 21];
static size_t pv_bn;
static char pv_case_name[64], pv_case_cite[320];
static int pv_case_state, pv_case_reply;
static long pv_cases, pv_frames, pv_wire_bytes;
static uint64_t pv_est_cycles;
static uint8_t pv_seq;
static pvframe_t pv_reply;
static int pv_have_reply;

static void pv_line(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(pv_buf + pv_bn, sizeof pv_buf - pv_bn, fmt, ap);
    va_end(ap);
    if (k < 0 || (size_t)k >= sizeof pv_buf - pv_bn) die("f6: case buffer overflow");
    pv_bn += (size_t)k;
}

static void pv_case_open(const pvdev_t *d, const char *name, const char *cite) {
    pv_bn = 0; pv_buf[0] = 0;
    snprintf(pv_case_name, sizeof pv_case_name, "%s", name);
    snprintf(pv_case_cite, sizeof pv_case_cite, "%s", cite);
    pv_case_state = d->state;
    pv_case_reply = 0;
}

static void pv_case_close(void) {
    fprintf(pv_out, "case %s state=%s expect=%s # %s\n", pv_case_name,
            PV_STATE_NAME[pv_case_state], pv_case_reply ? "reply" : "silence", pv_case_cite);
    fwrite(pv_buf, 1, pv_bn, pv_out);
    pv_cases++;
}

static void pv_account(long wire_bytes) {
    pv_frames++;
    pv_wire_bytes += wire_bytes;
    pv_est_cycles += (uint64_t)wire_bytes * PV_BYTE_CYCLES;
}

static void pv_emit_frame(const char *tag, const pvframe_t *f) {
    static char s[8192];
    int k = 0; long bytes = 0;
    for (int i = 0; i < f->n; i++) {
        if (f->w[i])               { k += sprintf(s + k, " ??");    bytes += 1; continue; }
        if (f->b[i] == PV_END)     { k += sprintf(s + k, " db dc"); bytes += 2; continue; }
        if (f->b[i] == PV_ESC)     { k += sprintf(s + k, " db dd"); bytes += 2; continue; }
        k += sprintf(s + k, " %02x", f->b[i]); bytes += 1;
    }
    k += sprintf(s + k, " c0"); bytes += 1;
    pv_line("%s%s\n", tag, s);
    pv_account(bytes);
}

static void pv_emit_raw(const char *tag, const uint8_t *wire, int wn) {
    static char s[8192];
    int k = 0;
    for (int i = 0; i < wn; i++) k += sprintf(s + k, " %02x", wire[i]);
    pv_line("%s%s\n", tag, s);
    pv_account(wn);
}

static void pv_tx_seq(pvdev_t *d, uint8_t type, const uint8_t *payload, int len, uint8_t seq) {
    pvframe_t f;
    uint8_t wire[2 * PV_FRAME_MAX + 2];
    int wn = 0;
    pv_frame(&f, type, seq, payload, NULL, len);
    for (int i = 0; i < f.n; i++) {
        if (f.b[i] == PV_END)      { wire[wn++] = PV_ESC; wire[wn++] = PV_ESC_END; }
        else if (f.b[i] == PV_ESC) { wire[wn++] = PV_ESC; wire[wn++] = PV_ESC_ESC; }
        else                         wire[wn++] = f.b[i];
    }
    wire[wn++] = PV_END;
    pv_emit_frame("tx", &f);
    pv_have_reply = pv_dev_wire(d, wire, wn, &pv_reply);
}

static void pv_tx(pvdev_t *d, uint8_t type, const uint8_t *payload, int len) {
    pv_tx_seq(d, type, payload, len, pv_seq++);
}

static void pv_tx_raw(pvdev_t *d, const uint8_t *wire, int wn) {
    pv_emit_raw("tx", wire, wn);
    pv_have_reply = pv_dev_wire(d, wire, wn, &pv_reply);
}

static void pv_rx(void) {
    if (pv_have_reply) { pv_emit_frame("rx", &pv_reply); pv_case_reply = 1; pv_have_reply = 0; }
    else {
        long w = (long)PV_WAIT_BYTES * PV_BYTE_CYCLES;
        pv_line("rx -\n");
        pv_line("wait %ld\n", w);
        pv_est_cycles += (uint64_t)w;
    }
}

static void pv_xchg(pvdev_t *d, uint8_t type, const uint8_t *payload, int len) {
    pv_tx(d, type, payload, len); pv_rx();
}

/* the F5 spans from F5_TOKEN.md, widened by -0/+4096 (PROTOCOL.md:471-484) */
static const long PV_W8_MIN = 33553064L,  PV_W8_MAX = 33558328L + 4096L;
static const long PV_W16_MIN = 67762472L, PV_W16_MAX = 67775010L + 4096L;
static const long PV_W64_MIN = 273067590L, PV_W64_MAX = 273067590L + 4096L;

static void pv_run_record(const char *name, const pvdev_t *d, int replayed, long cmin, long cmax, int fresh) {
    uint8_t op = d->key[4];
    int width = d->key[5];
    uint64_t a = pv_get64(d->key + 6), b = pv_get64(d->key + 14);
    const pvrun_t *ri = pv_run_find(op, width, a, b);
    if (!ri) die("f6: no oracle run for op %02x width %d", op, width);
    unsigned flags = (unsigned)(ri->degenerate ? 0x02 : 0x00) | (unsigned)(replayed ? 0x01 : 0x00);
    pv_line("run %s run_id=%08" PRIx32 " op=%02x width=%d a=%016" PRIx64 " b=%016" PRIx64
            " result=%016" PRIx64 " tokens=%ld flags=%02x cycles_min=%ld cycles_max=%ld\n",
            name, pv_get32(d->key), op, width, a, b, ri->r, ri->tokens, flags, cmin, cmax);
    if (fresh) pv_est_cycles += (uint64_t)cmax;
}

static void pv_complete(pvdev_t *d, const char *name, long cmin, long cmax) {
    pvframe_t f;
    pv_run_record(name, d, 0, cmin, cmax, 1);
    pv_dev_complete(d, &f);
    pv_emit_frame("rx", &f);
    pv_case_reply = 1;
}

/* ---- payload builders ---- */
static void pv_p_hello(uint8_t *p, int major, int minor) { p[0] = (uint8_t)major; p[1] = (uint8_t)minor; }
static void pv_p_begin(uint8_t *p, uint32_t len, const uint8_t *sha) { pv_put32(p, len); memcpy(p + 4, sha, 32); }
static int  pv_p_chunk(uint8_t *p, uint32_t off, const uint8_t *data, int n) {
    pv_put32(p, off); memcpy(p + 4, data, (size_t)n); return 4 + n;
}
static void pv_p_run(uint8_t *p, uint32_t id, uint8_t op, int w, uint64_t a, uint64_t b) {
    pv_put32(p, id); p[4] = op; p[5] = (uint8_t)w; pv_put64(p + 6, a); pv_put64(p + 14, b);
}

/* run the pinned model once per distinct RUN this transcript issues, so the
 * RESULT bytes and the LN_DEGENERATE flag come from the oracle */
static void pv_prepare_run(uint8_t op, int width, uint64_t a, uint64_t b) {
    if (pv_run_find(op, width, a, b)) return;
    if (pv_nruns == (int)(sizeof pv_runs / sizeof pv_runs[0])) die("f6: too many runs");
    long first = trace_token_index;
    uint64_t r = lockstep_run_op(M_OP_IDS[op - 0x20], a, b, width);
    pvrun_t *p = &pv_runs[pv_nruns++];
    p->op = op; p->width = width; p->a = a; p->b = b; p->r = r;
    p->degenerate = g_run_degenerate;
    p->tokens = trace_token_index - first;
    if (p->tokens != 3L * width + 1) die("f6: run completed %ld tokens, expected %ld", p->tokens, 3L * width + 1);
}

/* the escaped wire bytes of a frame, END included */
static int pv_wire_of(const pvframe_t *f, uint8_t *wire) {
    int wn = 0;
    for (int i = 0; i < f->n; i++) {
        if (f->b[i] == PV_END)      { wire[wn++] = PV_ESC; wire[wn++] = PV_ESC_END; }
        else if (f->b[i] == PV_ESC) { wire[wn++] = PV_ESC; wire[wn++] = PV_ESC_ESC; }
        else                          wire[wn++] = f->b[i];
    }
    wire[wn++] = PV_END;
    return wn;
}

/* ---- the transcript: one session, in the order the host sends it ---- */
static void pv_transcript(void) {
    pvdev_t dev;
    uint8_t p[300], wire[1024];
    pvframe_t f;
    int n, wn;
    uint8_t seq_saved;

    pv_dev_power_on(&dev);

    /* ---------------- group a: malformed input, all discarded ---------------- */
    /* PROTOCOL.md:1183-1190.  Every one of these leaves the device untouched:
     * still IDLE, still unnegotiated, and silent. */

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_frame(&f, H_HELLO, 0x01, p, NULL, 2);
    wn = pv_wire_of(&f, wire);
    wire[wn - 2] ^= 0xFF;                       /* corrupt the low CRC byte */
    pv_case_open(&dev, "a/crc_mismatch", "PROTOCOL.md:1185 CRC mismatch");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    pv_frame(&f, H_HELLO, 0x02, p, NULL, 2);
    wn = pv_wire_of(&f, wire);
    wire[4] = PV_END; wn = 5;                   /* END four bytes in */
    pv_case_open(&dev, "a/truncated_early_end", "PROTOCOL.md:1185 frame truncated by an early END");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    wn = 0;                                     /* LEN 2, three payload bytes: raw 9, needs 8 */
    wire[wn++] = H_HELLO; wire[wn++] = 0x03; wire[wn++] = 0x00; wire[wn++] = 0x02;
    wire[wn++] = 0x01; wire[wn++] = 0x00; wire[wn++] = 0x00;
    { uint16_t c = pv_crc16(wire, 7); wire[wn++] = (uint8_t)(c >> 8); wire[wn++] = (uint8_t)c; }
    wire[wn++] = PV_END;
    pv_case_open(&dev, "a/len_inconsistent_long", "PROTOCOL.md:1186 LEN inconsistent with the bytes received");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    wn = 0;                                     /* LEN 251, above the 250 cap */
    wire[wn++] = H_MODEL_CHUNK; wire[wn++] = 0x04; wire[wn++] = 0x00; wire[wn++] = 0xFB;
    { uint16_t c = pv_crc16(wire, 4); wire[wn++] = (uint8_t)(c >> 8); wire[wn++] = (uint8_t)c; }
    wire[wn++] = PV_END;
    pv_case_open(&dev, "a/len_above_250", "PROTOCOL.md:1187 LEN above 250");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    pv_frame(&f, H_HELLO, 0x05, p, NULL, 2);
    wn = pv_wire_of(&f, wire);
    memmove(wire + 6, wire + 4, (size_t)(wn - 4));
    wire[4] = PV_ESC; wire[5] = 0x00; wn += 2;  /* ESC followed by 0x00 */
    pv_case_open(&dev, "a/esc_violation", "PROTOCOL.md:1188 ESC followed by neither ESC_END nor ESC_ESC");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    for (wn = 0; wn < 300; wn++) wire[wn] = (uint8_t)(0x10 + (wn % 0x60));
    wire[wn++] = PV_END;
    pv_case_open(&dev, "a/over_256_unescaped", "PROTOCOL.md:1189 more than 256 unescaped bytes before an END");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    wn = 0; wire[wn++] = PV_END; wire[wn++] = PV_END;
    pv_case_open(&dev, "a/empty_frame", "PROTOCOL.md:107 an empty frame is ignored; :1190");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    wn = 0; wire[wn++] = PV_END; wire[wn++] = PV_END; wire[wn++] = PV_END;
    pv_case_open(&dev, "a/empty_frame_flush", "PROTOCOL.md:106-107 a leading END and repeated ENDs are legal");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    wn = 0;                                     /* five bytes: below the six-byte minimum */
    wire[wn++] = H_HELLO; wire[wn++] = 0x06; wire[wn++] = 0x00; wire[wn++] = 0x02; wire[wn++] = 0x01;
    wire[wn++] = PV_END;
    pv_case_open(&dev, "a/five_byte_frame", "PROTOCOL.md:112,1186 a frame shorter than TYPE|SEQ|LEN|CRC");
    pv_tx_raw(&dev, wire, wn); pv_rx(); pv_case_close();

    /* ---------------- group b: negotiation ---------------- */

    pv_case_open(&dev, "b/status_unlatched", "PROTOCOL.md:686 STATUS is answered whether or not the latch is set");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_p_begin(p, PV_IMAGE_BYTES, pv_pinned_sha);
    pv_case_open(&dev, "b/begin_unlatched", "PROTOCOL.md:663-666,1130 ERR_NOT_NEGOTIATED before HELLO");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    n = pv_p_chunk(p, 0, pv_image, 8);
    pv_case_open(&dev, "b/chunk_unlatched", "PROTOCOL.md:663-666,1130 ERR_NOT_NEGOTIATED before HELLO");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    pv_case_open(&dev, "b/end_unlatched", "PROTOCOL.md:663-666,1130 ERR_NOT_NEGOTIATED before HELLO");
    pv_xchg(&dev, H_MODEL_END, NULL, 0); pv_case_close();

    pv_p_run(p, 0, 0x23, 8, 0xA5, 0x3C);        /* run_id zero: step 4 must still win */
    pv_case_open(&dev, "b/run_unlatched", "PROTOCOL.md:1130-1136 step 4 ERR_NOT_NEGOTIATED precedes step 5 ERR_BAD_RUN_ID");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_put32(p, 0);
    pv_case_open(&dev, "b/abort_unlatched", "PROTOCOL.md:1130-1136 step 4 precedes step 5 for ABORT too");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_case_open(&dev, "b/reset_unlatched", "PROTOCOL.md:673,686 RESET is always answered; IDLE stays IDLE");
    pv_xchg(&dev, H_RESET, NULL, 0); pv_case_close();

    pv_p_hello(p, 2, 0);
    pv_case_open(&dev, "b/hello_major_mismatch", "PROTOCOL.md:671,1101 ERR_VERSION; :1499 the latch stays clear");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_case_open(&dev, "b/hello_negotiate", "PROTOCOL.md:670 HELLO_ACK; :1497 the latch is set");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    /* ---------------- group c: TYPE and LEN, from IDLE ---------------- */

    pv_case_open(&dev, "c/bad_type_00", "PROTOCOL.md:1102,1128 ERR_BAD_TYPE, detail is the TYPE");
    pv_xchg(&dev, 0x00, NULL, 0); pv_case_close();

    pv_case_open(&dev, "c/bad_type_09", "PROTOCOL.md:1102,1128 the first code above the host table");
    pv_xchg(&dev, 0x09, NULL, 0); pv_case_close();

    pv_case_open(&dev, "c/bad_type_81", "PROTOCOL.md:123,1102 a device TYPE sent by the host is unknown to the device");
    pv_xchg(&dev, 0x81, NULL, 0); pv_case_close();

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR); p[2] = 0;
    pv_case_open(&dev, "c/hello_len_3", "PROTOCOL.md:296,1103 ERR_BAD_LENGTH, detail is the LEN received");
    pv_xchg(&dev, H_HELLO, p, 3); pv_case_close();

    p[0] = 0;
    pv_case_open(&dev, "c/model_end_len_1", "PROTOCOL.md:300,1103 MODEL_END carries no payload");
    pv_xchg(&dev, H_MODEL_END, p, 1); pv_case_close();

    pv_p_run(p, 0x30000001u, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "c/run_len_21", "PROTOCOL.md:301,1021-1024 RUN is 4+1+1+8+8 = 22, payload fields only");
    pv_xchg(&dev, H_RUN, p, 21); pv_case_close();

    pv_put32(p, 0);
    pv_case_open(&dev, "c/chunk_len_4", "PROTOCOL.md:299,1103,1137 step 3 ERR_BAD_LENGTH precedes step 6 ERR_BAD_STATE");
    pv_xchg(&dev, H_MODEL_CHUNK, p, 4); pv_case_close();

    p[0] = 0;
    pv_case_open(&dev, "c/status_len_1", "PROTOCOL.md:302,1103 STATUS carries no payload");
    pv_xchg(&dev, H_STATUS, p, 1); pv_case_close();

    /* ---------------- group d, IDLE column ---------------- */
    /* PROTOCOL.md:668-686.  The three rows the matrix marks unreachable in this
     * column -- RUN repeat with matching and with differing key fields -- are
     * unreachable because the slot is empty, and no frame can reach them. */

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_case_open(&dev, "d/idle_hello_match", "PROTOCOL.md:670 HELLO, major matches, IDLE");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    pv_case_open(&dev, "d/idle_hello_differs", "PROTOCOL.md:671 HELLO, major differs, IDLE; the second frame restores the latch (:1497)");
    pv_p_hello(p, 3, 7); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_case_close();

    pv_case_open(&dev, "d/idle_status", "PROTOCOL.md:672 STATUS, IDLE; :430-434 bytes received zero, image hash 32 zero bytes");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_case_open(&dev, "d/idle_reset", "PROTOCOL.md:673 RESET in IDLE: ACK, stays IDLE");
    pv_xchg(&dev, H_RESET, NULL, 0); pv_case_close();
    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_case_open(&dev, "b/hello_relatch_after_idle_reset", "PROTOCOL.md:1499 RESET clears the latch, so the session renegotiates");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    pv_p_begin(p, PV_IMAGE_BYTES + 1, pv_pinned_sha);
    pv_case_open(&dev, "d/idle_begin_wrong_len", "PROTOCOL.md:675,963-967 ERR_IMAGE_IDENTITY and nothing changes");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    n = pv_p_chunk(p, 0, pv_image, 16);
    pv_case_open(&dev, "d/idle_chunk", "PROTOCOL.md:676 MODEL_CHUNK in IDLE: ERR_BAD_STATE");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    pv_case_open(&dev, "d/idle_model_end", "PROTOCOL.md:677 MODEL_END in IDLE: ERR_BAD_STATE; :1288 retry-stable");
    pv_xchg(&dev, H_MODEL_END, NULL, 0); pv_case_close();

    pv_p_run(p, 0, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "d/idle_run_id_zero", "PROTOCOL.md:678,786-795 run_id zero is rejected at step 5, before the state check");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x30000002u, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "d/idle_run_new", "PROTOCOL.md:679 RUN, new run_id, IDLE: ERR_BAD_STATE");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_put32(p, 0);
    pv_case_open(&dev, "d/idle_abort_zero", "PROTOCOL.md:682,880-884 ABORT target zero: ERR_BAD_RUN_ID at step 5");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_put32(p, 0x30000003u);
    pv_case_open(&dev, "d/idle_abort_nonzero", "PROTOCOL.md:683,878 ABORT against an empty slot: ERR_NO_RUN, run_id zero (:376)");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_p_begin(p, PV_IMAGE_BYTES, pv_pinned_sha);
    pv_case_open(&dev, "d/idle_begin_ok", "PROTOCOL.md:674 MODEL_BEGIN, declared length correct: ACK, to LOADING");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    /* ---------------- group d, LOADING column ---------------- */

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_case_open(&dev, "d/loading_hello_match", "PROTOCOL.md:670 HELLO, major matches, LOADING");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    pv_case_open(&dev, "d/loading_hello_differs", "PROTOCOL.md:671 HELLO, major differs, LOADING; the load is untouched");
    pv_p_hello(p, 0, 0); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_case_close();

    pv_case_open(&dev, "d/loading_status_empty", "PROTOCOL.md:672,436-438 LOADING with bytes received zero and a zero image hash");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_p_begin(p, 0, pv_pinned_sha);
    pv_case_open(&dev, "d/loading_begin_wrong_len", "PROTOCOL.md:675,971-973 the load in progress keeps its offset and partial digest");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    n = pv_p_chunk(p, 0, pv_image, PV_MAX_CHUNK);
    pv_case_open(&dev, "d/loading_chunk_ok", "PROTOCOL.md:676,996-1005 ACK, stays LOADING");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    pv_case_open(&dev, "d/loading_status_partial", "PROTOCOL.md:436-438 bytes received is the running count, image hash still zero");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_p_run(p, 0, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "d/loading_run_id_zero", "PROTOCOL.md:678 run_id zero, LOADING");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x30000004u, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "d/loading_run_new", "PROTOCOL.md:679 RUN, new run_id, LOADING: ERR_BAD_STATE");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_put32(p, 0);
    pv_case_open(&dev, "d/loading_abort_zero", "PROTOCOL.md:682 ABORT target zero, LOADING");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_put32(p, 0x30000005u);
    pv_case_open(&dev, "d/loading_abort_nonzero", "PROTOCOL.md:683 ABORT against an empty slot, LOADING: ERR_NO_RUN");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_case_open(&dev, "d/loading_model_end_short", "PROTOCOL.md:677,1029 MODEL_END check 1: received != declared, ERR_IMAGE_LENGTH, to IDLE");
    pv_xchg(&dev, H_MODEL_END, NULL, 0); pv_case_close();

    /* ---------------- group e: the model load ---------------- */

    pv_p_begin(p, PV_IMAGE_BYTES, pv_pinned_sha);
    pv_case_open(&dev, "e/begin_after_failed_end", "PROTOCOL.md:1288-1291 a failed MODEL_END is retry-stable: the host restarts from MODEL_BEGIN");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    n = pv_p_chunk(p, 0, pv_image, 1);
    pv_case_open(&dev, "e/chunk_len_min5", "PROTOCOL.md:1013-1019 the minimum chunk carries one data byte at LEN 5");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    n = pv_p_chunk(p, 1, pv_image + 1, PV_MAX_CHUNK);
    pv_case_open(&dev, "e/chunk_len_max250", "PROTOCOL.md:299,301 the maximum chunk is LEN 250: offset(4) plus 246 data bytes");
    seq_saved = pv_seq;
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    n = pv_p_chunk(p, 300, pv_image + 300, 16);
    pv_case_open(&dev, "e/chunk_offset_ahead", "PROTOCOL.md:1006,1253-1254 offset greater than expected: ERR_BAD_OFFSET, detail is the expected next offset (:493)");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    n = pv_p_chunk(p, 0xFFFFFFFFu, pv_image, PV_MAX_CHUNK);
    pv_case_open(&dev, "e/chunk_offset_wrap", "PROTOCOL.md:1002-1003 exclusive_end is evaluated at 64 bits, so an offset near 2^32 cannot wrap into range");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    n = pv_p_chunk(p, 1, pv_image + 1, PV_MAX_CHUNK);
    pv_case_open(&dev, "e/chunk_repeat_exact", "PROTOCOL.md:1240,1259-1262 a repeat with the same SEQ, offset and data re-ACKs, absorbs nothing");
    pv_tx_seq(&dev, H_MODEL_CHUNK, p, n, seq_saved); pv_rx(); pv_case_close();

    n = pv_p_chunk(p, 1, pv_image + 1, PV_MAX_CHUNK);
    p[4] ^= 0xFF;
    pv_case_open(&dev, "e/chunk_repeat_mismatch", "PROTOCOL.md:1263-1264 a repeat whose bytes differ: ERR_BAD_OFFSET");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    n = pv_p_chunk(p, 240, pv_image + 240, PV_MAX_CHUNK);
    pv_case_open(&dev, "e/chunk_straddle", "PROTOCOL.md:1255-1258,1267-1275 the bound test precedes the read: a straddling repeat is ERR_BAD_OFFSET with no read performed");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    pv_case_open(&dev, "e/status_mid_load", "PROTOCOL.md:436-438 the host resynchronizes on bytes received after a chunk error");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_p_begin(p, PV_IMAGE_BYTES, pv_pinned_sha);
    pv_case_open(&dev, "e/begin_restart_before_load", "PROTOCOL.md:1242-1243 a repeated MODEL_BEGIN in LOADING restarts the load from offset zero");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    pv_case_open(&dev, "e/load_full_image", "PROTOCOL.md:958-961 MODEL_BEGIN, then MODEL_CHUNK at strictly ascending contiguous offsets from zero, each answered by ACK");
    for (uint32_t off = 0; off < PV_IMAGE_BYTES; off += PV_MAX_CHUNK) {
        uint32_t left = PV_IMAGE_BYTES - off;
        int take = left < PV_MAX_CHUNK ? (int)left : PV_MAX_CHUNK;
        n = pv_p_chunk(p, off, pv_image + off, take);
        pv_tx(&dev, H_MODEL_CHUNK, p, n); pv_rx();
    }
    pv_case_close();
    if (dev.received != PV_IMAGE_BYTES) die("f6: load left %u bytes received", dev.received);

    pv_case_open(&dev, "e/model_end_ok", "PROTOCOL.md:1027-1035 the five checks pass; :1050 ACK and the state becomes READY");
    pv_xchg(&dev, H_MODEL_END, NULL, 0); pv_case_close();
    if (dev.state != ST_READY) die("f6: MODEL_END did not reach READY");

    /* ---------------- group d, READY column ---------------- */

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_case_open(&dev, "d/ready_hello_match", "PROTOCOL.md:670 HELLO, major matches, READY");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    pv_case_open(&dev, "d/ready_hello_differs", "PROTOCOL.md:671 HELLO, major differs, READY; the loaded image survives");
    pv_p_hello(p, 0xFF, 0xFF); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_case_close();

    pv_case_open(&dev, "d/ready_status", "PROTOCOL.md:672,439-441 READY reports the device-pinned image length and digest; :415 outcome EMPTY, run_id zero");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();
    { pvframe_t save = pv_reply;

    pv_p_begin(p, PV_IMAGE_BYTES - 1, pv_pinned_sha);
    pv_case_open(&dev, "d/ready_begin_wrong_len", "PROTOCOL.md:675,968-976 from READY the loaded, verified image survives a rejected MODEL_BEGIN");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    pv_case_open(&dev, "d/ready_status_after_begin_reject", "PROTOCOL.md:976 a command rejected before it takes effect must not take effect");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();
    if (memcmp(save.b + 4, pv_reply.b + 4, 47) != 0) die("f6: a rejected MODEL_BEGIN changed the reported state");
    }

    n = pv_p_chunk(p, 0, pv_image, 32);
    pv_case_open(&dev, "d/ready_chunk", "PROTOCOL.md:676 MODEL_CHUNK in READY: ERR_BAD_STATE");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    pv_case_open(&dev, "d/ready_model_end_idempotent", "PROTOCOL.md:677,1244-1245 a repeated MODEL_END in READY re-ACKs without re-verifying and stays READY");
    pv_xchg(&dev, H_MODEL_END, NULL, 0); pv_case_close();

    pv_p_run(p, 0, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "d/ready_run_id_zero", "PROTOCOL.md:678,786-795 run_id zero, READY");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_put32(p, 0);
    pv_case_open(&dev, "d/ready_abort_zero", "PROTOCOL.md:682,880-884 ABORT target zero, READY");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_put32(p, 0x30000006u);
    pv_case_open(&dev, "d/ready_abort_nonzero_empty", "PROTOCOL.md:683,878 ABORT with an empty slot, READY: ERR_NO_RUN");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    /* ---------------- group f: RUN payload validation, from READY ---------------- */
    /* PROTOCOL.md:1138 -- ERR_BAD_OP, then ERR_BAD_WIDTH, then
     * ERR_OPERAND_RANGE, in field order.  The slot is still empty, so every one
     * of these is a new transaction that passes step 5 and fails at step 7. */

    {
        static const struct { const char *name; uint8_t op; const char *why; } bad_ops[] = {
            { "f/bad_op_04", 0x04, "raw model token AND" },
            { "f/bad_op_05", 0x05, "raw model token OR" },
            { "f/bad_op_06", 0x06, "raw model token XOR" },
            { "f/bad_op_0a", 0x0A, "raw model token ADD" },
            { "f/bad_op_0b", 0x0B, "raw model token SUB" },
            { "f/bad_op_1f", 0x1F, "one below the operation range" },
            { "f/bad_op_25", 0x25, "one above the operation range" },
        };
        for (size_t i = 0; i < sizeof bad_ops / sizeof bad_ops[0]; i++) {
            char cite[320];
            snprintf(cite, sizeof cite,
                     "PROTOCOL.md:242-261,1109 ERR_BAD_OP, detail is the rejected op (:495): %s",
                     bad_ops[i].why);
            pv_p_run(p, 0x40000010u + (uint32_t)i, bad_ops[i].op, 8, 0xA5, 0x3C);
            pv_case_open(&dev, bad_ops[i].name, cite);
            pv_xchg(&dev, H_RUN, p, 22); pv_case_close();
        }
    }

    pv_p_run(p, 0x40000020u, 0x23, 0, 0, 0);
    pv_case_open(&dev, "f/bad_width_0", "PROTOCOL.md:265,1110 width outside 1 to 64; detail is the rejected width (:496)");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x40000021u, 0x23, 65, 0, 0);
    pv_case_open(&dev, "f/bad_width_65", "PROTOCOL.md:265,1110 one above the width range");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x40000022u, 0x23, 255, 0, 0);
    pv_case_open(&dev, "f/bad_width_ff", "PROTOCOL.md:265,1110 width is one byte, so 255 is the largest value the field can carry");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x40000023u, 0x23, 8, 0x100, 0x3C);
    pv_case_open(&dev, "f/operand_a_range", "PROTOCOL.md:276-278,1111 a has a nonzero bit at or above width; detail zero (:497)");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x40000024u, 0x23, 8, 0xA5, 0x8000000000000000ULL);
    pv_case_open(&dev, "f/operand_b_range", "PROTOCOL.md:276-278,1111 b has a nonzero bit at or above width");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x40000025u, 0x00, 0, 0xFFFF, 0xFFFF);
    pv_case_open(&dev, "f/op_before_width", "PROTOCOL.md:1138 field order: op, width and both operands are wrong and the answer is ERR_BAD_OP");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x40000026u, 0x23, 0, 0xFFFF, 0xFFFF);
    pv_case_open(&dev, "f/width_before_operand", "PROTOCOL.md:1138 field order: width and both operands are wrong and the answer is ERR_BAD_WIDTH");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    /* ---------------- group g: the three runs, replay and reuse ---------------- */

    pv_p_run(p, 0x11110001u, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "g/run_w8_add", "PROTOCOL.md:1053-1055 RUN is answered immediately by ACK and the state becomes RUNNING; :328-341 the RESULT fields; F5_TOKEN.md run_n8 for the cycles bounds");
    seq_saved = pv_seq;
    pv_tx(&dev, H_RUN, p, 22); pv_rx();
    pv_complete(&dev, "g/run_w8_add", PV_W8_MIN, PV_W8_MAX);
    pv_case_close();

    pv_case_open(&dev, "g/replay_w8", "PROTOCOL.md:836-838,812-820 a byte-for-byte retransmission replays the stored RESULT with REPLAYED set, under the repeat's own SEQ; the cycles bytes are the stored ones, not a new measurement");
    pv_tx_seq(&dev, H_RUN, p, 22, seq_saved);
    pv_run_record("g/replay_w8", &dev, 1, PV_W8_MIN, PV_W8_MAX, 0);
    pv_rx();
    pv_case_close();

    pv_p_run(p, 0x11110001u, 0x23, 8, 0xA5, 0x3D);
    pv_case_open(&dev, "g/reuse_w8", "PROTOCOL.md:779-784,1116 a repeat whose key fields differ: ERR_RUN_ID_REUSE naming the key's run_id (:374)");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x11110002u, 0x20, 16, 0xF0F0, 0x3C3C);
    pv_case_open(&dev, "g/run_w16_and", "PROTOCOL.md:242-248 op 0x20 is AND; F5_TOKEN.md run_n16 for the cycles bounds");
    pv_tx(&dev, H_RUN, p, 22); pv_rx();
    pv_complete(&dev, "g/run_w16_and", PV_W16_MIN, PV_W16_MAX);
    pv_case_close();

    pv_p_run(p, 0x11110003u, 0x23, 64, 0xFFFFFFFFFFFFFFFFULL, 0x1);
    pv_case_open(&dev, "g/run_w64_add", "PROTOCOL.md:265 the maximum width; :332 tokens is 1 + 3*width; F5_TOKEN.md run_n64 for the cycles bounds");
    pv_tx(&dev, H_RUN, p, 22); pv_rx();
    pv_complete(&dev, "g/run_w64_add", PV_W64_MIN, PV_W64_MAX);
    pv_case_close();

    /* ---------------- group h: ABORT ---------------- */

    pv_put32(p, 0x11110003u);
    pv_case_open(&dev, "h/abort_target_ended", "PROTOCOL.md:876,886-893 the target already produced its terminal response: ERR_RUN_ENDED naming the key's run_id (:375)");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_put32(p, 0x77777777u);
    pv_case_open(&dev, "h/abort_no_such", "PROTOCOL.md:877 a target that matches no transaction the device holds: ERR_NO_RUN, run_id zero");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_p_run(p, 0x11110004u, 0x23, 64, 0xFFFFFFFFFFFFFFFFULL, 0x1);
    pv_case_open(&dev, "h/run_w64_for_abort", "PROTOCOL.md:679 RUN accepted from READY; the group d RUNNING column is injected while this operation is in flight");
    seq_saved = pv_seq;
    pv_tx(&dev, H_RUN, p, 22); pv_rx();
    pv_case_close();
    { uint8_t running_key[22]; memcpy(running_key, dev.key, 22);

    /* ---------------- group d, RUNNING column ---------------- */

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_case_open(&dev, "d/running_hello_match", "PROTOCOL.md:670,684 HELLO is always answered, RUNNING included");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    pv_case_open(&dev, "d/running_hello_differs", "PROTOCOL.md:671,1499 ERR_VERSION clears the latch mid-run; the second frame restores it");
    pv_p_hello(p, 9, 9); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR); pv_tx(&dev, H_HELLO, p, 2); pv_rx();
    pv_case_close();

    pv_case_open(&dev, "d/running_status_pending", "PROTOCOL.md:672,411-413 outcome PENDING is the only case where token index applies; :465 servicing this STATUS is counted in cycles");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_p_begin(p, PV_IMAGE_BYTES, pv_pinned_sha);
    pv_case_open(&dev, "d/running_begin_ok", "PROTOCOL.md:674,687-688 BUSY applies to the four commands that would change model or run state during RUNNING");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    pv_p_begin(p, 1, pv_pinned_sha);
    pv_case_open(&dev, "d/running_begin_wrong_len", "PROTOCOL.md:675,1145-1149 state precedes payload: BUSY, and the length is never compared");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    n = pv_p_chunk(p, 0, pv_image, 64);
    pv_case_open(&dev, "d/running_chunk", "PROTOCOL.md:676 MODEL_CHUNK during RUNNING: BUSY");
    pv_xchg(&dev, H_MODEL_CHUNK, p, n); pv_case_close();

    pv_case_open(&dev, "d/running_model_end", "PROTOCOL.md:677 MODEL_END during RUNNING: BUSY");
    pv_xchg(&dev, H_MODEL_END, NULL, 0); pv_case_close();

    pv_p_run(p, 0x50000001u, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "d/running_run_new", "PROTOCOL.md:679 RUN with a new run_id during RUNNING: BUSY");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0x50000002u, 0x23, 0, 0xFFFF, 0xFFFF);
    pv_case_open(&dev, "d/running_run_bad_width", "PROTOCOL.md:1145-1147 a RUN with a bad width sent during RUNNING answers BUSY, not ERR_BAD_WIDTH");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_p_run(p, 0, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "d/running_run_id_zero", "PROTOCOL.md:678,1131-1136 step 5 precedes step 6: ERR_BAD_RUN_ID, not BUSY");
    pv_xchg(&dev, H_RUN, p, 22); pv_case_close();

    pv_case_open(&dev, "d/running_run_repeat", "PROTOCOL.md:681,836 a repeat of the running transaction: ACK, no new operation");
    pv_tx_seq(&dev, H_RUN, running_key, 22, seq_saved); pv_rx(); pv_case_close();

    pv_put32(p, 0);
    pv_case_open(&dev, "d/running_abort_zero", "PROTOCOL.md:682,880-884 ABORT target zero during RUNNING: ERR_BAD_RUN_ID");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_put32(p, 0x66666666u);
    pv_case_open(&dev, "d/running_abort_nonzero", "PROTOCOL.md:683,877 an ABORT that misses the target is rejected and changes nothing (:866); :466 its cycles are counted");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    /* ---------------- group h continues: the abort itself ---------------- */

    pv_put32(p, 0x11110004u);
    pv_case_open(&dev, "h/abort_match_running", "PROTOCOL.md:874 ACK, to READY, operation abandoned, outcome ABORTED, no terminal response; :1198-1200 any later device output fails the run");
    pv_xchg(&dev, H_ABORT, p, 4);
    pv_rx();
    pv_case_close();
    }

    pv_case_open(&dev, "i/status_ready_aborted", "PROTOCOL.md:411-415 outcome ABORTED with token index zero and the key's run_id retained");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_put32(p, 0x11110004u);
    pv_case_open(&dev, "h/abort_repeat_aborted", "PROTOCOL.md:875 the idempotent repeat: ACK, no effect");
    pv_xchg(&dev, H_ABORT, p, 4); pv_case_close();

    pv_p_run(p, 0x11110004u, 0x23, 64, 0xFFFFFFFFFFFFFFFFULL, 0x1);
    pv_case_open(&dev, "h/run_repeat_aborted", "PROTOCOL.md:839,842-851 a repeat whose outcome is ABORTED answers ACK and starts nothing");
    pv_xchg(&dev, H_RUN, p, 22);
    pv_rx();
    pv_case_close();

    pv_p_run(p, 0x11110005u, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "h/run_w8_after_abort", "PROTOCOL.md:851-853 a rerun after an abort is a new transaction under a new run_id; the RESULT is g/run_w8_add's byte for byte apart from run_id and cycles");
    pv_tx(&dev, H_RUN, p, 22); pv_rx();
    pv_complete(&dev, "h/run_w8_after_abort", PV_W8_MIN, PV_W8_MAX);
    pv_case_close();

    /* ---------------- group i: STATUS_REP canonical values, and RESET ---------------- */

    pv_case_open(&dev, "i/status_ready_result", "PROTOCOL.md:411-418 READY with outcome RESULT: token index zero, run_id the key's, image hash and bytes received the pinned constants");
    seq_saved = pv_seq;
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();
    { pvframe_t save = pv_reply;

    pv_case_open(&dev, "i/status_repeat_equal", "PROTOCOL.md:408-410 a host can compare STATUS_REP frames for equality: the same STATUS retransmitted answers byte for byte");
    pv_tx_seq(&dev, H_STATUS, NULL, 0, seq_saved); pv_rx(); pv_case_close();
    if (memcmp(save.b, pv_reply.b, (size_t)save.n) != 0 || save.n != pv_reply.n)
        die("f6: two identical STATUS commands answered differently");
    }

    pv_case_open(&dev, "i/status_slot_untouched_after_bad_run", "PROTOCOL.md:1138,419-421 a RUN rejected at step 7 starts nothing and leaves no stale slot values");
    pv_p_run(p, 0x60000001u, 0x23, 0, 0, 0);
    pv_tx(&dev, H_RUN, p, 22); pv_rx();
    pv_tx(&dev, H_STATUS, NULL, 0); pv_rx();
    pv_case_close();

    pv_case_open(&dev, "i/status_after_rejected_abort", "PROTOCOL.md:866-870 an ABORT answered with an error changes nothing, not the slot and not the state");
    pv_put32(p, 0x60000002u);
    pv_tx(&dev, H_ABORT, p, 4); pv_rx();
    pv_tx(&dev, H_STATUS, NULL, 0); pv_rx();
    pv_case_close();

    pv_p_run(p, 0x11110006u, 0x23, 8, 0xA5, 0x3C);
    pv_case_open(&dev, "i/reset_from_running", "PROTOCOL.md:673 RESET during RUNNING: ACK, to IDLE, no terminal response; :856 the slot is emptied; :1499 the latch is cleared");
    pv_tx(&dev, H_RUN, p, 22); pv_rx();
    pv_tx(&dev, H_RESET, NULL, 0); pv_rx();
    pv_rx();
    pv_case_close();

    pv_case_open(&dev, "i/status_after_reset", "PROTOCOL.md:411-421,430-434 after RESET: IDLE, outcome EMPTY, run_id zero, bytes received zero, image hash 32 zero bytes");
    pv_xchg(&dev, H_STATUS, NULL, 0); pv_case_close();

    pv_p_begin(p, PV_IMAGE_BYTES, pv_pinned_sha);
    pv_case_open(&dev, "i/begin_after_reset_unlatched", "PROTOCOL.md:1499 RESET cleared the negotiation latch, so a correct MODEL_BEGIN answers ERR_NOT_NEGOTIATED");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    pv_p_hello(p, PV_VER_MAJOR, PV_VER_MINOR);
    pv_case_open(&dev, "b/hello_after_reset", "PROTOCOL.md:1497 a matching HELLO sets the latch again");
    pv_xchg(&dev, H_HELLO, p, 2); pv_case_close();

    pv_p_begin(p, PV_IMAGE_BYTES, pv_pinned_sha);
    pv_case_open(&dev, "d/idle_begin_for_reset", "PROTOCOL.md:674 back to LOADING so the RESET row of that column can be exercised");
    pv_xchg(&dev, H_MODEL_BEGIN, p, 36); pv_case_close();

    pv_case_open(&dev, "d/loading_reset", "PROTOCOL.md:673 RESET in LOADING: ACK, to IDLE, the partial load discarded");
    pv_xchg(&dev, H_RESET, NULL, 0); pv_case_close();

    /* ---------------- group j: assertions the transcript cannot express as bytes ---------------- */

    pv_case_open(&dev, "j/cycles_half_open",
        "PROTOCOL.md:471-480 assert: cycles counts rising edges in [start, end) -- the edge that commits the key and enters RUNNING is counted, the edge that latches the result is not, so a result available on the next edge reports 1");
    pv_line("tx -\n"); pv_line("rx -\n"); pv_case_close();

    pv_case_open(&dev, "j/cycles_transport_excluded",
        "PROTOCOL.md:463-466 assert: neither the inbound RUN, its ACK, nor the outbound RESULT is counted, while a STATUS or a rejected ABORT serviced during RUNNING is");
    pv_line("tx -\n"); pv_line("rx -\n"); pv_case_close();

    pv_case_open(&dev, "j/replayed_not_a_measurement",
        "PROTOCOL.md:836-838 assert: a RESULT with REPLAYED set carries the stored cycles of the original operation, so a consumer must not treat it as a fresh measurement of the repeat");
    pv_line("tx -\n"); pv_line("rx -\n"); pv_case_close();
}

/* ---- the self-check: re-parse the transcript and replay it ---- */

static int pv_hexnib(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* a tx or rx byte list: two hex digits is one wire byte, "??" is one decoded
 * byte of unknown value.  Returns the token count, or -1 for "-". */
static int pv_tokens(const char *s, uint8_t *b, uint8_t *w) {
    int n = 0;
    while (*s == ' ') s++;
    if (s[0] == '-' && (s[1] == '\0' || s[1] == '\n')) return -1;
    while (*s) {
        while (*s == ' ') s++;
        if (*s == '\0' || *s == '\n') break;
        if (s[0] == '?' && s[1] == '?') { b[n] = 0; w[n] = 1; n++; s += 2; continue; }
        int hi = pv_hexnib(s[0]), lo = pv_hexnib(s[1]);
        if (hi < 0 || lo < 0) die("f6 selfcheck: bad token '%.2s'", s);
        b[n] = (uint8_t)(hi << 4 | lo); w[n] = 0; n++; s += 2;
    }
    return n;
}

/* wire bytes with wildcard holes -> the decoded frame.  0 if the wire form is
 * not decodable, which is what every group a case must be. */
static int pv_decode(const uint8_t *b, const uint8_t *w, int n, pvframe_t *f) {
    memset(f, 0, sizeof *f);
    int m = 0, i = 0;
    for (; i < n; i++) {
        if (w[i]) { if (m >= PV_FRAME_MAX) return 0; f->w[m] = 1; f->b[m++] = 0; continue; }
        if (b[i] == PV_END) break;
        uint8_t v = b[i];
        if (v == PV_ESC) {
            if (i + 1 >= n || w[i + 1]) return 0;
            uint8_t e = b[++i];
            if (e == PV_ESC_END) v = PV_END;
            else if (e == PV_ESC_ESC) v = PV_ESC;
            else return 0;
        }
        if (m >= PV_FRAME_MAX) return 0;
        f->b[m] = v; f->w[m] = 0; m++;
    }
    if (i != n - 1 || b[n - 1] != PV_END || w[n - 1]) return 0;   /* exactly one trailing END */
    f->n = m;
    if (m < 6 || m > 256) return 0;
    int len = (int)f->b[2] << 8 | f->b[3];
    if (f->w[2] || f->w[3] || len > 250 || m != 6 + len) return 0;
    /* the CRC: recomputed when the frame is fully known, structural otherwise */
    int wild = 0;
    for (int k = 0; k < m; k++) if (f->w[k]) wild = 1;
    if (!wild) {
        uint16_t want = (uint16_t)((uint16_t)f->b[4 + len] << 8 | f->b[5 + len]);
        if (pv_crc16(f->b, 4 + len) != want) return 0;
    } else if (!f->w[4 + len] || !f->w[5 + len]) {
        die("f6 selfcheck: a frame with an unknown byte must have an unknown CRC");
    }
    return 1;
}

static void pv_selfcheck(const char *path, long want_cases, long want_frames) {
    static char line[65536];
    static uint8_t tb[PV_FRAME_MAX * 3], tw[PV_FRAME_MAX * 3];
    FILE *fp = fopen(path, "rb");
    if (!fp) die("f6 selfcheck: cannot reopen %s", path);
    pvdev_t d;
    pvframe_t pending, got;
    int have = 0, open_case = 0, saw_reply = 0, expect_reply = 0, is_group_a = 0;
    long cases = 0, frames = 0, lineno = 0;
    char cname[128] = "";
    pv_dev_power_on(&d);

    if (!fgets(line, sizeof line, fp)) die("f6 selfcheck: empty file");
    lineno++;
    { long hc = -1, hf = -1;
      if (sscanf(line, "F6_PROTOCOL_VECTORS cases=%ld frames=%ld", &hc, &hf) != 2)
          die("f6 selfcheck: bad header line");
      if (hc != want_cases || hf != want_frames)
          die("f6 selfcheck: header says cases=%ld frames=%ld, the producer wrote %ld and %ld", hc, hf, want_cases, want_frames);
    }

    while (fgets(line, sizeof line, fp)) {
        lineno++;
        if (line[0] == '#') continue;
        if (line[0] == '\n') die("f6 selfcheck: blank line at %ld", lineno);
        if (strncmp(line, "case ", 5) == 0) {
            if (open_case && saw_reply != expect_reply)
                die("f6 selfcheck: case %s declared expect=%s", cname, expect_reply ? "reply" : "silence");
            char st[16], ex[16];
            if (sscanf(line, "case %127s state=%15s expect=%15s", cname, st, ex) != 3)
                die("f6 selfcheck: bad case line at %ld", lineno);
            if (strcmp(st, PV_STATE_NAME[d.state]) != 0)
                die("f6 selfcheck: case %s says state=%s, the model is in %s", cname, st, PV_STATE_NAME[d.state]);
            expect_reply = strcmp(ex, "reply") == 0;
            is_group_a = strncmp(cname, "a/", 2) == 0;
            open_case = 1; saw_reply = 0; cases++;
            if (have) die("f6 selfcheck: a reply was still owed when case %s opened", cname);
            continue;
        }
        if (!open_case) die("f6 selfcheck: line %ld before any case", lineno);
        if (strncmp(line, "tx", 2) == 0) {
            int n = pv_tokens(line + 2, tb, tw);
            if (n < 0) continue;                                  /* "tx -": an assertion-only case */
            for (int i = 0; i < n; i++) if (tw[i]) die("f6 selfcheck: a tx line may not carry ??");
            frames++;
            int decoded = pv_decode(tb, tw, n, &got);
            if (is_group_a && decoded) die("f6 selfcheck: case %s must be discarded but decodes", cname);
            if (!is_group_a && !decoded) die("f6 selfcheck: case %s has an undecodable tx", cname);
            have = pv_dev_wire(&d, tb, n, &pending);
            if (is_group_a && have) die("f6 selfcheck: case %s produced a reply", cname);
            continue;
        }
        if (strncmp(line, "rx", 2) == 0) {
            int n = pv_tokens(line + 2, tb, tw);
            if (n < 0) { if (have) die("f6 selfcheck: case %s owes a reply but the line says rx -", cname); continue; }
            frames++;
            if (!have) die("f6 selfcheck: case %s expects a reply the model does not send", cname);
            if (!pv_decode(tb, tw, n, &got)) die("f6 selfcheck: undecodable rx in case %s", cname);
            if (got.n != pending.n) die("f6 selfcheck: reply length differs in case %s", cname);
            for (int i = 0; i < got.n; i++) {
                if (got.w[i] != pending.w[i]) die("f6 selfcheck: wildcard mask differs at byte %d of case %s", i, cname);
                if (!got.w[i] && got.b[i] != pending.b[i])
                    die("f6 selfcheck: reply byte %d differs in case %s (%02x vs %02x)", i, cname, got.b[i], pending.b[i]);
            }
            have = 0; saw_reply = 1;
            continue;
        }
        if (strncmp(line, "wait ", 5) == 0) {
            if (have) die("f6 selfcheck: case %s waits while a reply is owed", cname);
            continue;
        }
        if (strncmp(line, "run ", 4) == 0) {
            char rname[128];
            unsigned rid, op, flags;
            long width, tokens, cmin, cmax;
            unsigned long long a, b, res;
            if (sscanf(line, "run %127s run_id=%x op=%x width=%ld a=%llx b=%llx result=%llx tokens=%ld flags=%x cycles_min=%ld cycles_max=%ld",
                       rname, &rid, &op, &width, &a, &b, &res, &tokens, &flags, &cmin, &cmax) != 11)
                die("f6 selfcheck: bad run line at %ld", lineno);
            if (cmin > cmax) die("f6 selfcheck: cycles_min above cycles_max at %ld", lineno);
            const pvrun_t *ri = pv_run_find((uint8_t)op, (int)width, a, b);
            if (!ri || ri->r != res || ri->tokens != tokens)
                die("f6 selfcheck: run line at %ld does not match the oracle", lineno);
            if (pv_get32(d.key) != rid) die("f6 selfcheck: run line at %ld names a run the slot does not hold", lineno);
            if (!(flags & 0x01)) { pv_dev_complete(&d, &pending); have = 1; }
            else if (!have) die("f6 selfcheck: a REPLAYED run record with no reply owed at %ld", lineno);
            continue;
        }
        die("f6 selfcheck: unrecognized line at %ld", lineno);
    }
    if (open_case && saw_reply != expect_reply)
        die("f6 selfcheck: case %s declared expect=%s", cname, expect_reply ? "reply" : "silence");
    if (have) die("f6 selfcheck: a reply was still owed at end of file");
    fclose(fp);
    if (cases != want_cases) die("f6 selfcheck: %ld case lines, header says %ld", cases, want_cases);
    if (frames != want_frames) die("f6 selfcheck: %ld frames, header says %ld", frames, want_frames);
    printf("F6_PROTOCOL_SELFCHECK=PASS cases=%ld frames=%ld\n", cases, frames);
}

/* ---- the F6 protocol transcript command ---- */
static void pv_unhex(const char *hex, uint8_t *out, int n) {
    for (int i = 0; i < n; i++) {
        int hi = pv_hexnib(hex[2 * i]), lo = pv_hexnib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) die("bad hex string '%s'", hex);
        out[i] = (uint8_t)(hi << 4 | lo);
    }
}

static int cmd_f6_protocol(int argc, char **argv) {
    const char *path = argv[2];
    const char *image_path = NULL, *build_id_hex = NULL;
    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) image_path = argv[++i];
        else if (strcmp(argv[i], "--build-id") == 0 && i + 1 < argc) build_id_hex = argv[++i];
        else die("unknown argument %s", argv[i]);
    }
    if (!image_path) die("f6-protocol needs --image <model_image.bin>");

    /* the CRC the whole transcript rests on, against its published check value */
    if (pv_crc16((const uint8_t *)"123456789", 9) != 0x29B1)
        die("CRC-16/CCITT-FALSE self-test failed");

    FILE *img = fopen(image_path, "rb");
    if (!img) die("cannot read %s", image_path);
    size_t got = fread(pv_image, 1, sizeof pv_image, img);
    fclose(img);
    if (got != PV_IMAGE_BYTES) die("%s is %zu bytes, the image is %d", image_path, got, PV_IMAGE_BYTES);

    pv_unhex(PV_IMAGE_SHA_HEX, pv_pinned_sha, 32);
    pv_unhex(PV_FINGERPRINT_HEX, pv_fingerprint, 8);

    /* the SHA-256 in this file must reproduce image_identity.json's digest */
    { uint8_t h[32];
      pv_sha256(pv_image, PV_IMAGE_BYTES, h);
      if (memcmp(h, pv_pinned_sha, 32) != 0) die("SHA-256 self-test failed against image_identity.json");
    }
    if (memcmp(pv_image + 96, pv_fingerprint, 8) != 0)
        die("the image's fingerprint field is not %s", PV_FINGERPRINT_HEX);

    /* the build id: the first 8 bytes of the SHA-256 over the canonical
     * manifest below, which is this producer's stand-in until F7 bakes the
     * synthesis manifest of MEMORY.md:255-300 into the device */
    char manifest[512];
    int mn = snprintf(manifest, sizeof manifest,
                      "int-bitgpt-protocol/1.0 model=%s image_sha256=%s image_bytes=%d "
                      "fingerprint=%s clock_hz=%d baud=%d\n",
                      PV_MODEL_ID, PV_IMAGE_SHA_HEX, PV_IMAGE_BYTES,
                      PV_FINGERPRINT_HEX, PV_CLOCK_HZ, PV_BAUD);
    if (mn <= 0 || mn >= (int)sizeof manifest) die("manifest does not fit");
    { uint8_t h[32];
      pv_sha256((const uint8_t *)manifest, mn, h);
      memcpy(pv_build_id, h, 8);
    }
    if (build_id_hex) {
        if (strlen(build_id_hex) != 16) die("--build-id takes 16 hex digits");
        pv_unhex(build_id_hex, pv_build_id, 8);
    }

    /* the runs this transcript issues, through the pinned model */
    g_quiet = 1; g_f5 = 0; out = NULL;
    pv_prepare_run(0x23, 8, 0xA5, 0x3C);
    pv_prepare_run(0x20, 16, 0xF0F0, 0x3C3C);
    pv_prepare_run(0x23, 64, 0xFFFFFFFFFFFFFFFFULL, 0x1);

    char tmp_path[4096];
    snprintf(tmp_path, sizeof tmp_path, "%s.body", path);
    pv_out = fopen(tmp_path, "wb");
    if (!pv_out) die("cannot write %s", tmp_path);
    pv_transcript();
    fclose(pv_out);

    FILE *fo = fopen(path, "wb");
    if (!fo) die("cannot write %s", path);
    char sha_hex[65], bid_hex[17];
    for (int i = 0; i < 32; i++) snprintf(sha_hex + 2 * i, 3, "%02x", pv_pinned_sha[i]);
    for (int i = 0; i < 8; i++) snprintf(bid_hex + 2 * i, 3, "%02x", pv_build_id[i]);
    fprintf(fo, "F6_PROTOCOL_VECTORS cases=%ld frames=%ld model=%s image_sha256=%s "
                "image_bytes=%d divisor=%d build_id=%s\n",
            pv_cases, pv_frames, PV_MODEL_ID, sha_hex, PV_IMAGE_BYTES, PV_DIVISOR, bid_hex);
    fprintf(fo, "# tx and rx carry wire bytes, SLIP-escaped, END included. A token is two hex\n");
    fprintf(fo, "#   digits (one wire byte) or ?? (one decoded frame byte whose value cannot be\n");
    fprintf(fo, "#   known before the run: a RESULT's eight cycles bytes, a RUNNING STATUS_REP's\n");
    fprintf(fo, "#   or a BUSY's four token index bytes, and the two CRC bytes that cover them).\n");
    fprintf(fo, "#   Decode the wire bytes, then match ?? against exactly one decoded byte.\n");
    fprintf(fo, "# run records the operation a following RESULT reports; cycles_min and cycles_max\n");
    fprintf(fo, "#   are F5_TOKEN.md's measured spans widened by -0/+4096. flags bit 0 REPLAYED,\n");
    fprintf(fo, "#   bit 1 LN_DEGENERATE. wait is in device clock cycles at %d Hz.\n", PV_CLOCK_HZ);
    fprintf(fo, "# tx - is a case that puts nothing on the wire and asserts what its comment says.\n");
    fprintf(fo, "# build_id manifest: %s", manifest);
    { char buf[65536]; size_t n;
      FILE *fb = fopen(tmp_path, "rb");
      if (!fb) die("cannot reopen %s", tmp_path);
      while ((n = fread(buf, 1, sizeof buf, fb)) > 0) fwrite(buf, 1, n, fo);
      fclose(fb);
    }
    fclose(fo);
    remove(tmp_path);

    pv_selfcheck(path, pv_cases, pv_frames);
    printf("F6_PROTOCOL_WRITTEN cases=%ld frames=%ld wire_bytes=%ld est_cycles=%" PRIu64 " path=%s\n",
           pv_cases, pv_frames, pv_wire_bytes, pv_est_cycles, path);
    return 0;
}

int main(int argc, char **argv) {
    model_init_constants();
    if (ATTN_SCALE != ((fixed_t)1 << 46)) die("ATTN_SCALE is not 2^46");
    if (EPS != FP_ONE / 100000 || AMAX_MIN != EPS) die("EPS/AMAX_MIN differ from the documented constants");
    if (M_OP_BCAST != 0 || M_ACT_RELU != 1 || M_D != 32 || M_H != 2 || M_W != 6 || M_LOOP != 3 || M_L != 3 || M_VOCAB != 17) die("model geometry differs from the documented profile");
    if (argc == 3 && strcmp(argv[1], "f4") == 0) return cmd_engine("F4", argv[2], 4);
    if (argc == 3 && strcmp(argv[1], "f5") == 0) return cmd_engine("F5", argv[2], 5);
    if (argc == 3 && strcmp(argv[1], "f6") == 0) return cmd_engine("F6", argv[2], 6);
    if (argc >= 3 && strcmp(argv[1], "f6-protocol") == 0) return cmd_f6_protocol(argc, argv);
    if (argc == 3 && strcmp(argv[1], "pack-check") == 0) return cmd_pack_check(argv[2]);
    fprintf(stderr, "usage: fpga_vectors f4|f5|f6 <out-file>\n"
                    "     | fpga_vectors f6-protocol <out-file> --image <model_image.bin> [--build-id <16 hex>]\n"
                    "     | fpga_vectors pack-check <model_image.bin>\n");
    return 2;
}
