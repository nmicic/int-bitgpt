/* T5 E2-dump variant of the vendored verifier. Identical to vendor/bitgpt_verify.c
 * except the three M_E2DUMP-guarded blocks (helper + one dump call at each of the two
 * enumeration predict sites). Without -DM_E2DUMP this compiles identically to vendor.
 *
 * bitgpt_verify.c — proof, not test: exhaustive verification of a windowed bitgpt stream model.
 *
 *   gcc -O2 -o bitgpt_verify bitgpt_verify.c        (fp_math.h, bitgpt_model.h, model_int.h next to it)
 *   ./bitgpt_verify                                  verify every op
 *   ./bitgpt_verify --ops add,sub                    subset
 *   ./bitgpt_verify --set fc1_w 0 1234 -1            set ternary weight (tensor, layer, index, value) then verify
 *   ./bitgpt_verify --xor tok_emb 0 17 0x100000000   xor a bit mask into a fixed_t table entry (tensor, layer, index, mask)
 *
 * CLI numeric bases: layer/index/value are strict decimal; mask is strtoull base 0 (0x-hex, 0-octal, decimal) and
 * must be a nonnegative nonzero integer with no sign, whitespace, or trailing garbage. Any malformed argument, any
 * out-of-range coordinate, and any mutation set whose net effect is the unmutated model exits 2 WITHOUT a verdict
 * line: exit 0 + CERTIFICATE and exit 1 + NO CERTIFICATE are reserved for delivered verdicts.
 * Consumer rule: rc 2 is HARNESSFAIL regardless of stdout content. (One pathological corner exists: a transient
 * stdout failure mid-run sets ferror while a later flush can still land the verdict line, giving rc 2 WITH a
 * verdict line on disk. rc gates first, so such a row must never be counted as a verdict.)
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
#include <errno.h>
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
    fprintf(stderr, "verifier has no bit-level semantics for op %s\n", n); exit(2);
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

#ifdef M_E2DUMP
/* one canonical line per enumerated context, emitted at the exact predict() site the
 * certificate uses. key = the enumeration's own loop indices; margin + all M_VOCAB
 * logits as fixed_t (Q16.48) hex. stdout only; verdict lines untouched.
 * v1.1 (ADR-009): margin via unsigned subtraction — defined for every operand pair
 * (the signed int64 subtraction was UB on overflow). If the true difference ever
 * exceeded int64 the printed value would wrap mod 2^64 and the comparator's exact
 * margin-vs-logits cross-check would die rc 2: overflow is fail-closed, never silent. */
static void e2dump(const char *kind, int op, int i, unsigned long long m, int spb, int apb, int bpb) {
    printf("E2 op=%s kind=%s i=%d spb=%d apb=%d bpb=%d m=%llu margin=%lld logits=",
           M_OP_NAMES[op], kind, i, spb, apb, bpb, m,
           (long long)((uint64_t)logits[BIT1] - (uint64_t)logits[BIT0]));
    for (int v = 0; v < M_VOCAB; v++)
        printf("%016llx%s", (unsigned long long)(uint64_t)logits[v], v + 1 < M_VOCAB ? "," : "\n");
}
#endif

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
#ifdef M_E2DUMP
            e2dump("base", op, i, (unsigned long long)m, 0, 0, 0);
#endif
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
#ifdef M_E2DUMP
            e2dump("step", op, i, (unsigned long long)m, spb, apb, bpb);
#endif
            if (got != want) {
                n_fail++;
                uint64_t fa = (a << (pb + 1)) | ((uint64_t)apb << pb), fb = (b << (pb + 1)) | ((uint64_t)bpb << pb);
                report_fail(op, i, fa, fb, spb, want, got);
            }
        }
    }
}

/* ---- mutation support: name -> (pointer, count, type) ------------------------------------------------------- */
/* Table order matches the original fingerprint names[] order — the fingerprint value depends on it. */
typedef struct { const char *name; int per_layer; int is_i8; long n; } tinfo_t;
static const tinfo_t TENSORS[] = {
    {"qkv_w", 1, 1, 3L * M_D * M_D}, {"proj_w", 1, 1, (long)M_D * M_D}, {"fc1_w", 1, 1, 4L * M_D * M_D},
    {"fc2_w", 1, 1, 4L * M_D * M_D}, {"head_w", 0, 1, (long)M_VOCAB * M_D}, {"tok_emb", 0, 0, (long)M_VOCAB * M_D},
    {"sig_emb", 0, 0, (long)M_NSIG * M_D}, {"seg_emb", 0, 0, 5L * M_D}, {"lnf_w", 0, 0, M_D}, {"lnf_b", 0, 0, M_D},
    {"ln1_w", 1, 0, M_D}, {"ln1_b", 1, 0, M_D}, {"ln2_w", 1, 0, M_D}, {"ln2_b", 1, 0, M_D},
    {"qkv_b", 1, 0, 3L * M_D}, {"proj_b", 1, 0, M_D}, {"fc1_b", 1, 0, 4L * M_D}, {"fc2_b", 1, 0, M_D},
};
#define NTENSORS ((int)(sizeof(TENSORS) / sizeof(*TENSORS)))
static void *tensor_ptr(int t, long layer) {  /* layer already validated against TENSORS[t].per_layer */
    switch (t) {
    case 0: return (void *)QKV_W[layer];  case 1: return (void *)PROJ_W[layer];
    case 2: return (void *)FC1_W[layer];  case 3: return (void *)FC2_W[layer];
    case 4: return (void *)head_w;        case 5: return (void *)tok_emb;
    case 6: return (void *)sig_emb;       case 7: return (void *)seg_emb;
    case 8: return (void *)lnf_w;         case 9: return (void *)lnf_b;
    case 10: return (void *)LN1_W[layer]; case 11: return (void *)LN1_B[layer];
    case 12: return (void *)LN2_W[layer]; case 13: return (void *)LN2_B[layer];
    case 14: return (void *)QKV_B[layer]; case 15: return (void *)PROJ_B[layer];
    case 16: return (void *)FC1_B[layer]; case 17: return (void *)FC2_B[layer];
    default: fprintf(stderr, "internal: bad tensor id %d\n", t); exit(2);
    }
}
typedef struct { const char *name; void *p; long n; int is_i8; } tensor_t;
static tensor_t find_tensor(const char *name, long layer) {
    for (int k = 0; k < NTENSORS; k++) {
        if (strcmp(name, TENSORS[k].name)) continue;
        if (TENSORS[k].per_layer ? (layer < 0 || layer >= M_L) : (layer != 0)) {
            fprintf(stderr, "tensor %s: layer %ld out of range (%s)\n", name, layer,
                    TENSORS[k].per_layer ? "want 0..M_L-1" : "global tensor, want 0");
            exit(2);
        }
        tensor_t t = {name, tensor_ptr(k, layer), TENSORS[k].n, TENSORS[k].is_i8};
        return t;
    }
    fprintf(stderr, "unknown tensor %s\n", name); exit(2);
}
/* FNV-1a over every weight table in TENSORS[] order, so a certificate names the exact model.
   Scope: the 18 mutable tables only — the *_beta bitlinear scales are compile-time constants
   outside the mutation surface and are NOT hashed. Do not add them: every recorded fingerprint
   (2029174846cf3fa4 d32, 68396c6cc7ad50a3 d64, all mutated-model 9th-field values) depends on
   this exact byte order and coverage. */
static uint64_t fingerprint(void) {
    uint64_t h = 1469598103934665603ULL;
    for (int k = 0; k < NTENSORS; k++)
        for (int l = 0; l < (TENSORS[k].per_layer ? M_L : 1); l++) {
            const unsigned char *p = tensor_ptr(k, l);
            long bytes = TENSORS[k].n * (TENSORS[k].is_i8 ? 1 : (long)sizeof(fixed_t));
            for (long i = 0; i < bytes; i++) { h ^= p[i]; h *= 1099511628211ULL; }
        }
    return h;
}
/* strict CLI parsing: any trailing garbage, overflow, or empty string is a usage error (exit 2), never a
   silently-mutated coordinate 0. Mask 0 is rejected because XOR by 0 is a no-op that would still certify. */
static long parse_long(const char *s, const char *what) {
    char *end; errno = 0;
    /* strtol itself would skip leading whitespace and accept '+'; require the string to
       start with '-' or a digit so the accepted grammar is exactly -?[0-9]+ */
    if (!(s[0] == '-' || (s[0] >= '0' && s[0] <= '9'))) { fprintf(stderr, "bad %s '%s'\n", what, s); exit(2); }
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end) { fprintf(stderr, "bad %s '%s'\n", what, s); exit(2); }
    return v;
}
static uint64_t parse_mask(const char *s) {
    char *end; errno = 0;
    /* masks are nonnegative: a leading '-' would be wrapped by strtoull ('-1' ->
       0xffffffffffffffff), so require a digit first (0x... starts with '0') */
    if (!(s[0] >= '0' && s[0] <= '9')) { fprintf(stderr, "bad mask '%s'\n", s); exit(2); }
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || end == s || *end) { fprintf(stderr, "bad mask '%s'\n", s); exit(2); }
    if (v == 0) { fprintf(stderr, "mask 0 is a no-op mutation, refusing\n"); exit(2); }
    return (uint64_t)v;
}

int main(int argc, char **argv) {
    model_init_constants();
    int use[M_NOPS]; for (int o = 0; o < M_NOPS; o++) use[o] = 1;
    int nmut = 0;
    uint64_t fp0 = fingerprint();   /* unmutated-model fingerprint, for the net-zero gate below */
    for (int k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--ops") && k + 1 < argc) {
            for (int o = 0; o < M_NOPS; o++) use[o] = 0;
            const char *lst = argv[++k];
            /* strtok collapses empty fields, so 'and,' or 'and,,xor' would silently pass —
               reject the malformed list shapes outright */
            size_t ll = strlen(lst);
            if (ll == 0 || lst[0] == ',' || lst[ll - 1] == ',' || strstr(lst, ",,")) {
                fprintf(stderr, "--ops: malformed op list '%s'\n", lst); return 2;
            }
            char *s = strdup(lst);
            if (!s) { fprintf(stderr, "out of memory\n"); return 2; }
            int any = 0;
            for (char *tok = strtok(s, ","); tok; tok = strtok(NULL, ",")) {
                int hit = 0;
                for (int o = 0; o < M_NOPS; o++) if (!strcmp(tok, M_OP_NAMES[o])) { use[o] = 1; hit = 1; }
                if (!hit) { fprintf(stderr, "unknown op '%s'\n", tok); free(s); return 2; }
                any = 1;
            }
            free(s);
            if (!any) { fprintf(stderr, "--ops: empty op list\n"); return 2; }
        } else if (!strcmp(argv[k], "--set") && k + 4 < argc) {
            long layer = parse_long(argv[k + 2], "layer");
            tensor_t t = find_tensor(argv[k + 1], layer);
            long idx = parse_long(argv[k + 3], "index");
            long v = parse_long(argv[k + 4], "value");
            if (!t.is_i8 || idx < 0 || idx >= t.n || v < -1 || v > 1) { fprintf(stderr, "bad --set\n"); return 2; }
            printf("mutation: %s[%s][%ld] %d -> %d\n", argv[k + 1], argv[k + 2], idx, ((int8_t *)t.p)[idx], (int)v);
            ((int8_t *)t.p)[idx] = (int8_t)v; nmut++; k += 4;
        } else if (!strcmp(argv[k], "--xor") && k + 4 < argc) {
            long layer = parse_long(argv[k + 2], "layer");
            tensor_t t = find_tensor(argv[k + 1], layer);
            long idx = parse_long(argv[k + 3], "index");
            uint64_t mask = parse_mask(argv[k + 4]);
            if (t.is_i8 || idx < 0 || idx >= t.n) { fprintf(stderr, "bad --xor\n"); return 2; }
            ((fixed_t *)t.p)[idx] ^= (fixed_t)mask; nmut++; k += 4;
            printf("mutation: %s[%s][%ld] ^= 0x%llx\n", argv[k - 3], argv[k - 2], idx, (unsigned long long)mask);
        } else { fprintf(stderr, "usage: see header of bitgpt_verify.c\n"); return 2; }
    }
    int nsel = 0; for (int o = 0; o < M_NOPS; o++) nsel += use[o];
    if (!nsel) { fprintf(stderr, "no ops selected, nothing to certify\n"); return 2; }
    /* net-zero gate: a mutation set whose combined effect leaves every hashed byte unchanged
       (identity --set, self-cancelling --xor pair) would print `| MUTATED` yet verify the
       baseline model — refusing here keeps "MUTATED banner + certificate" meaningful and
       keeps adversarial NOCERT gates honest. Subsumes the mask-0 refusal. */
    if (nmut > 0 && fingerprint() == fp0) {
        fprintf(stderr, "mutation set cancels to the baseline model (net no-op), refusing to certify\n");
        return 2;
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
        /* an empty enumeration must never certify anything. Step positions exist iff
           i_hi > i_lo in verify_step, i.e. M_SIG_MOD > 0 or M_SIG_NONE > I_BASE+1; a finite
           significance table wholly covered by base cases legitimately enumerates zero step
           contexts, and base-only coverage IS the advertised "up to the table limit" claim.
           On every current geometry verify_base always yields >=1 and a live step loop >=4
           contexts, so this guard is belt-only today — it exists for future geometry/config
           changes, not as live coverage of any present path. */
        int step_expected = M_SIG_MOD > 0 || M_SIG_NONE > I_BASE + 1;
        if (c0 == 0 || (step_expected && n_ctx == 0)) {
            fprintf(stderr, "op %s: empty enumeration (base %ld contexts, step %ld contexts), refusing to certify\n",
                    M_OP_NAMES[o], c0, n_ctx);
            return 2;
        }
        int ok = (f0 + n_fail) == 0; all_ok &= ok;
        printf("%-4s base %5ld contexts %ld fail | step %6ld contexts %ld fail -> %s\n", M_OP_NAMES[o], c0, f0, n_ctx, n_fail,
               ok ? (M_SIG_MOD ? "PROVEN for every width" : "PROVEN up to the significance-table limit") : "FAILED");
    }
    printf("%s\n", all_ok ? "CERTIFICATE: all selected ops proven exact" : "NO CERTIFICATE");
    /* the verdict line is the product: if stdout writes were lost (closed fd, full disk),
       rc 0/1 without the line would be misread by rc-only consumers — demote to rc 2 */
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "stdout write failure, verdict line not delivered\n");
        return 2;
    }
    return all_ok ? 0 : 1;
}
