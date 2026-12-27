/*
 * bitgpt_verify.c — proof, not test: exhaustive verification of a windowed bitgpt stream model.
 *
 *   gcc -O2 -o bitgpt_verify bitgpt_verify.c        (fp_math.h, bitgpt_model.h, model_int.h next to it)
 *   ./bitgpt_verify                                  verify every op
 *   ./bitgpt_verify --ops add,sub                    subset
 *   ./bitgpt_verify --set fc1_w 0 1234 -1            set ternary weight (tensor, layer, index, value) then verify
 *   ./bitgpt_verify --xor tok_emb 0 17 0x100000000   xor a bit mask into a fixed_t table entry (tensor, layer, index, mask)
 *
 * Why this is a proof. The logits that decide result bit r_i depend only on the last RF = 1 + LOOP*(W-1) tokens
 * of the stream plus the OP token (each windowed attention layer widens the dependence by W-1 tokens). So r_i is a
 * function of a bounded context: the (a,b) bits of the last few positions, the model's own previous r tokens in
 * that context, and nothing else. Induction on i:
 *   base:   for every i whose context reaches the start of the stream, enumerate all (a,b) assignments and run the
 *           real sequence from the OP token;
 *   step:   for every later i (one representative per significance phase when --sig_mod is used, every i up to the
 *           table limit otherwise), enumerate all (a,b) assignments inside the context plus the (a,b,state) of the
 *           partially visible bit below it, put the TRUE r tokens in the context (inductive hypothesis: previous
 *           outputs were correct), run the context from a reset model, and check the predicted r_i.
 * If every context is correct, the model is a correct n-bit ALU for every n. If a mutated model still passes, the
 * mutation is *proven* behaviorally silent - on every input of every width, not on a battery.
 *
 * Enumerating (a,b,state) of the partial bit (rather than its r token freely) keeps the enumeration exactly the
 * reachable contexts, so every reported failure is a real wrong output on some concrete input.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "fp_math.h"
#define M_CONST
#include "model_int.h"
#include "bitgpt_model.h"

#define RF_TOK (1 + M_LOOP * (M_W - 1))     /* tokens the logits at a position can depend on (incl. itself) */
#define BACK (RF_TOK - 2)                    /* tokens before a_i b_i */
#define FULL (BACK / 3)                      /* complete earlier bits (r,b,a) inside the context */
#define PART (BACK % 3)                      /* 0: none, 1: r only, 2: r and b of the bit below those */
#define I_BASE ((RF_TOK - 3) / 3)            /* i <= I_BASE: context reaches the start of the stream */

enum { K_AND, K_OR, K_XOR, K_ADD, K_SUB };
static int kind_of(const char *n) {
    if (!strcmp(n, "and")) return K_AND;
    if (!strcmp(n, "or")) return K_OR;
    if (!strcmp(n, "xor")) return K_XOR;
    if (!strcmp(n, "add")) return K_ADD;
    if (!strcmp(n, "sub")) return K_SUB;
    fprintf(stderr, "verifier has no bit-level semantics for op %s\n", n); exit(1);
}
/* one bit of the op: (a,b,state) -> (r, next state). state = carry (add) or borrow (sub). */
static inline int step(int kind, int a, int b, int s, int *s2) {
    switch (kind) {
    case K_AND: *s2 = 0; return a & b;
    case K_OR:  *s2 = 0; return a | b;
    case K_XOR: *s2 = 0; return a ^ b;
    case K_ADD: *s2 = (a & b) | ((a ^ b) & s); return a ^ b ^ s;
    default:    *s2 = ((!a) & b) | ((!(a ^ b)) & s); return a ^ b ^ s;
    }
}

static fixed_t logits[M_VOCAB];
static int tpos;
static void begin(int op_tok) { tpos = 0; forward_token(op_tok, M_SIG_NONE, SEG_OP, tpos++, logits); }
static void feed(int bit, int j, int seg) { forward_token(BIT0 + bit, sig_of(j), seg, tpos++, logits); }
static int predict(void) { return logits[BIT1] > logits[BIT0]; }

static long n_ctx, n_fail;
static void report_fail(int op, int i, uint64_t a, uint64_t b, int s_in, int want, int got) {
    if (n_fail < 8)
        printf("  FAIL %s i=%d a=0x%llx b=0x%llx state_in=%d want r_i=%d got %d\n", M_OP_NAMES[op], i,
               (unsigned long long)a, (unsigned long long)b, s_in, want, got);
}

/* base cases: run the real stream from the OP token for i = 0..I_BASE over all (a,b) of bits 0..i */
static void verify_base(int op, int kind) {
    for (int i = 0; i <= I_BASE; i++) {
        int nb = i + 1;
        for (uint64_t m = 0; m < (1ULL << (2 * nb)); m++) {
            uint64_t a = m & ((1ULL << nb) - 1), b = m >> nb;
            begin(M_OP_IDS[op]);
            int s = 0, want = 0, s2;
            for (int j = 0; j <= i; j++) {
                int r = step(kind, (a >> j) & 1, (b >> j) & 1, s, &s2);
                feed((a >> j) & 1, j, SEG_A); feed((b >> j) & 1, j, SEG_B);
                if (j == i) want = r; else feed(r, j, SEG_R);
                s = s2;
            }
            n_ctx++;
            int got = predict();
            if (got != want) { n_fail++; report_fail(op, i, a, b, 0, want, got); }
        }
    }
}

/* inductive step: context = [partial bit pb: (b_pb) (r_pb)] [bits pb+1..i: a b r] ... [a_i b_i]; previous r true. */
static void verify_step(int op, int kind) {
    int nstate = (kind == K_ADD || kind == K_SUB) ? 2 : 1;
    int i_lo = I_BASE + 1, i_hi = M_SIG_MOD ? I_BASE + 1 + M_SIG_MOD : M_SIG_NONE;   /* one i per phase, or every i */
    for (int i = i_lo; i < i_hi; i++) {
        int pb = i - FULL - 1;                                   /* the partially visible bit (>= 0 since i > I_BASE) */
        for (int spb = 0; spb < nstate; spb++)
        for (int apb = 0; apb < 2; apb++)
        for (int bpb = 0; bpb < 2; bpb++)
        for (uint64_t m = 0; m < (1ULL << (2 * (FULL + 1))); m++) {
            uint64_t a = m & ((1ULL << (FULL + 1)) - 1), b = m >> (FULL + 1);   /* bits pb+1..i, LSB = bit pb+1 */
            int s2, s;
            int rpb = step(kind, apb, bpb, spb, &s2);            /* true r of the partial bit and the state it passes up */
            s = s2;
            begin(M_OP_IDS[op]);
            if (PART == 2) feed(bpb, pb, SEG_B);
            if (PART >= 1) feed(rpb, pb, SEG_R);
            int want = 0;
            for (int k = 0; k <= FULL; k++) {
                int j = pb + 1 + k, aj = (a >> k) & 1, bj = (b >> k) & 1;
                int r = step(kind, aj, bj, s, &s2);
                feed(aj, j, SEG_A); feed(bj, j, SEG_B);
                if (k == FULL) want = r; else feed(r, j, SEG_R);
                s = s2;
            }
            n_ctx++;
            int got = predict();
            if (got != want) {
                n_fail++;
                uint64_t fa = (a << (pb + 1)) | ((uint64_t)apb << pb), fb = (b << (pb + 1)) | ((uint64_t)bpb << pb);
                report_fail(op, i, fa, fb, spb, want, got);
            }
        }
    }
}

/* ---- mutation support: name -> (pointer, count, type) ------------------------------------------------------- */
typedef struct { const char *name; void *p; long n; int is_i8; } tensor_t;
static tensor_t find_tensor(const char *name, int layer) {
    tensor_t t = {name, NULL, 0, 0};
    if (!strcmp(name, "qkv_w"))  { t.p = (void *)QKV_W[layer];  t.n = 3L * M_D * M_D; t.is_i8 = 1; }
    else if (!strcmp(name, "proj_w")) { t.p = (void *)PROJ_W[layer]; t.n = (long)M_D * M_D; t.is_i8 = 1; }
    else if (!strcmp(name, "fc1_w"))  { t.p = (void *)FC1_W[layer];  t.n = 4L * M_D * M_D; t.is_i8 = 1; }
    else if (!strcmp(name, "fc2_w"))  { t.p = (void *)FC2_W[layer];  t.n = 4L * M_D * M_D; t.is_i8 = 1; }
    else if (!strcmp(name, "head_w")) { t.p = (void *)head_w;       t.n = (long)M_VOCAB * M_D; t.is_i8 = 1; }
    else if (!strcmp(name, "tok_emb")) { t.p = (void *)tok_emb; t.n = (long)M_VOCAB * M_D; }
    else if (!strcmp(name, "sig_emb")) { t.p = (void *)sig_emb; t.n = (long)M_NSIG * M_D; }
    else if (!strcmp(name, "seg_emb")) { t.p = (void *)seg_emb; t.n = 5L * M_D; }
    else if (!strcmp(name, "lnf_w")) { t.p = (void *)lnf_w; t.n = M_D; }
    else if (!strcmp(name, "lnf_b")) { t.p = (void *)lnf_b; t.n = M_D; }
    else if (!strcmp(name, "ln1_w")) { t.p = (void *)LN1_W[layer]; t.n = M_D; }
    else if (!strcmp(name, "ln1_b")) { t.p = (void *)LN1_B[layer]; t.n = M_D; }
    else if (!strcmp(name, "ln2_w")) { t.p = (void *)LN2_W[layer]; t.n = M_D; }
    else if (!strcmp(name, "ln2_b")) { t.p = (void *)LN2_B[layer]; t.n = M_D; }
    else if (!strcmp(name, "qkv_b")) { t.p = (void *)QKV_B[layer]; t.n = 3L * M_D; }
    else if (!strcmp(name, "proj_b")) { t.p = (void *)PROJ_B[layer]; t.n = M_D; }
    else if (!strcmp(name, "fc1_b")) { t.p = (void *)FC1_B[layer]; t.n = 4L * M_D; }
    else if (!strcmp(name, "fc2_b")) { t.p = (void *)FC2_B[layer]; t.n = M_D; }
    else { fprintf(stderr, "unknown tensor %s\n", name); exit(1); }
    return t;
}
static uint64_t fingerprint(void) {   /* FNV-1a over every weight table, so a certificate names the exact model */
    uint64_t h = 1469598103934665603ULL;
    const char *names[] = {"qkv_w", "proj_w", "fc1_w", "fc2_w", "head_w", "tok_emb", "sig_emb", "seg_emb", "lnf_w", "lnf_b",
                           "ln1_w", "ln1_b", "ln2_w", "ln2_b", "qkv_b", "proj_b", "fc1_b", "fc2_b"};
    for (unsigned k = 0; k < sizeof(names) / sizeof(*names); k++) {
        int per_layer = strcmp(names[k], "head_w") && strncmp(names[k], "tok", 3) && strncmp(names[k], "sig", 3) &&
                        strncmp(names[k], "seg", 3) && strncmp(names[k], "lnf", 3);
        for (int l = 0; l < (per_layer ? M_L : 1); l++) {
            tensor_t t = find_tensor(names[k], l);
            const unsigned char *p = t.p; long bytes = t.n * (t.is_i8 ? 1 : (long)sizeof(fixed_t));
            for (long i = 0; i < bytes; i++) { h ^= p[i]; h *= 1099511628211ULL; }
        }
    }
    return h;
}

int main(int argc, char **argv) {
    model_init_constants();
    int use[M_NOPS]; for (int o = 0; o < M_NOPS; o++) use[o] = 1;
    int nmut = 0;
    for (int k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--ops") && k + 1 < argc) {
            for (int o = 0; o < M_NOPS; o++) use[o] = 0;
            char *s = strdup(argv[++k]);
            for (char *tok = strtok(s, ","); tok; tok = strtok(NULL, ","))
                for (int o = 0; o < M_NOPS; o++) if (!strcmp(tok, M_OP_NAMES[o])) use[o] = 1;
        } else if (!strcmp(argv[k], "--set") && k + 4 < argc) {
            tensor_t t = find_tensor(argv[k + 1], atoi(argv[k + 2])); long idx = atol(argv[k + 3]); int v = atoi(argv[k + 4]);
            if (!t.is_i8 || idx < 0 || idx >= t.n || v < -1 || v > 1) { fprintf(stderr, "bad --set\n"); return 2; }
            printf("mutation: %s[%s][%ld] %d -> %d\n", argv[k + 1], argv[k + 2], idx, ((int8_t *)t.p)[idx], v);
            ((int8_t *)t.p)[idx] = (int8_t)v; nmut++; k += 4;
        } else if (!strcmp(argv[k], "--xor") && k + 4 < argc) {
            tensor_t t = find_tensor(argv[k + 1], atoi(argv[k + 2])); long idx = atol(argv[k + 3]);
            uint64_t mask = strtoull(argv[k + 4], NULL, 0);
            if (t.is_i8 || idx < 0 || idx >= t.n) { fprintf(stderr, "bad --xor\n"); return 2; }
            ((fixed_t *)t.p)[idx] ^= (fixed_t)mask; nmut++; k += 4;
            printf("mutation: %s[%s][%ld] ^= 0x%llx\n", argv[k - 3], argv[k - 2], idx, (unsigned long long)mask);
        } else { fprintf(stderr, "usage: see header of bitgpt_verify.c\n"); return 2; }
    }
    printf("model fingerprint %016llx | d=%d L=%d(x%d) W=%d sig_mod=%d | receptive field %d tokens = bits i-%d..i (+%d partial tokens), base i<=%d%s\n",
           (unsigned long long)fingerprint(), M_D, M_L, M_LOOP, M_W, M_SIG_MOD, RF_TOK, FULL, PART, I_BASE, nmut ? " | MUTATED" : "");
    int all_ok = 1;
    for (int o = 0; o < M_NOPS; o++) {
        if (!use[o]) continue;
        int kind = kind_of(M_OP_NAMES[o]);
        long c0, f0;
        n_ctx = n_fail = 0; verify_base(o, kind); c0 = n_ctx; f0 = n_fail;
        n_ctx = n_fail = 0; verify_step(o, kind);
        int ok = (f0 + n_fail) == 0; all_ok &= ok;
        printf("%-4s base %5ld contexts %ld fail | step %6ld contexts %ld fail -> %s\n", M_OP_NAMES[o], c0, f0, n_ctx, n_fail,
               ok ? (M_SIG_MOD ? "PROVEN for every width" : "PROVEN up to the significance-table limit") : "FAILED");
    }
    printf("%s\n", all_ok ? "CERTIFICATE: all selected ops proven exact" : "NO CERTIFICATE");
    return all_ok ? 0 : 1;
}
