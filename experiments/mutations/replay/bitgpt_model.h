/*
 * bitgpt_model.h — integer-only forward pass of a bitgpt2 ternary stream model on fp_math.h (Q16.48).
 * Shared by bitgpt_int.c (ALU battery + golden hash) and bitgpt_verify.c (exhaustive proof + mutation census).
 * Include AFTER fp_math.h and model_int.h. Define M_CONST empty before including model_int.h to make the
 * weight tables mutable (mutation census); default is const.
 */
#ifndef BITGPT_MODEL_H
#define BITGPT_MODEL_H
#include <string.h>
#include <stdint.h>
#define BIT0 1
#define BIT1 2
#define SEG_OP 0
#define SEG_A 1
#define SEG_B 2
#define SEG_R 4
#define DH (M_D / M_H)

static fixed_t kring[M_LOOP][M_W][M_D], vring[M_LOOP][M_W][M_D];
static fixed_t kop[M_LOOP][M_D], vop[M_LOOP][M_D];
static fixed_t ATTN_SCALE, EPS, GELU_C1, GELU_C2, AMAX_MIN;

#ifdef E2_CAPTURE
/* E2 head-input capture: the head bitlinear's quantized input and scale depend only on the
   hidden state, never on head_w, so retaining (xq, scale) per context lets an offline oracle
   recompute any head-row logit exactly: y[o] = low64(acc * scale), acc = sum xq[i]*row[i]. */
static int8_t e2_cap_xq[M_D];
static fixed_t e2_cap_scale;
#endif

/* LayerNorm over M_D (biased variance, eps 1e-5); g/b may be NULL (BitLinear's internal norm). */
static void layernorm(const fixed_t *x, const fixed_t *g, const fixed_t *b, fixed_t *out, int n) {
    fp_w128 sum = fp_w_from_i64(0);
    for (int i = 0; i < n; i++) sum = fp_w_add(sum, fp_w_from_i64(x[i]));
    fixed_t mean = fp_w_to_i64(fp_w_divs(sum, fp_w_from_i64(n)));
    fp_w128 ss = fp_w_from_i64(0);
    for (int i = 0; i < n; i++) { fixed_t d = x[i] - mean; ss = fp_w_add(ss, fp_w_muls(d, d)); }
    fixed_t var = fp_w_to_i64(fp_w_asr(fp_w_divs(ss, fp_w_from_i64(n)), FP_PRECISION));
    fixed_t inv = fp_inv_sqrt(var + EPS);
    for (int i = 0; i < n; i++) {
        fixed_t v = fp_mul(x[i] - mean, inv);
        out[i] = g ? fp_mul(v, g[i]) + b[i] : v;
    }
}

static inline int round_to_int(fixed_t v) {
    return v >= 0 ? (int)((v + FP_HALF) >> FP_PRECISION) : -(int)((-v + FP_HALF) >> FP_PRECISION);
}

/* BitLinear: y = (quant8(layernorm(x)) @ Wt^T) * (beta / s) + bias, with Wt in {-1,0,1}. */
static void bitlinear(const fixed_t *x, int in, int outn, const int8_t *wt, fixed_t beta, const fixed_t *bias, fixed_t *y) {
    fixed_t xn[4 * M_D];
    int8_t xq[4 * M_D];
    layernorm(x, NULL, NULL, xn, in);
    fixed_t amax = AMAX_MIN;
    for (int i = 0; i < in; i++) if (fp_abs(xn[i]) > amax) amax = fp_abs(xn[i]);
    fixed_t s = fp_div(fp_from_int(M_QMAX), amax);
    for (int i = 0; i < in; i++) {
        int r = round_to_int(fp_mul(xn[i], s));
        if (r > M_QMAX) r = M_QMAX;
        if (r < -M_QMAX - 1) r = -M_QMAX - 1;
        xq[i] = (int8_t)r;
    }
    fixed_t scale = fp_div(beta, s);
#ifdef E2_CAPTURE
    /* bound: e2_cap_xq is int8_t[M_D]; wt == head_w identifies the head bitlinear call site,
       whose `in` is M_D by the model geometry (head_w is [M_VOCAB][M_D]) — the pointer identity
       is what guarantees the memcpy stays within the M_D destination */
    if (wt == head_w) { memcpy(e2_cap_xq, xq, (size_t)in); e2_cap_scale = scale; }
#endif
    for (int o = 0; o < outn; o++) {
        int32_t acc = 0;                                   /* pure integer add/sub */
        const int8_t *row = wt + (size_t)o * in;
        for (int i = 0; i < in; i++) acc += (int32_t)xq[i] * row[i];
        y[o] = fp_w_to_i64(fp_w_muls((int64_t)acc, scale)) + (bias ? bias[o] : 0);  /* acc is an integer: acc*Q16.48 = Q16.48 */
    }
}

/* GELU (tanh form): 0.5*x*(1+tanh(z)) = x*sigmoid(2z), z = sqrt(2/pi)*(x + 0.044715 x^3) */
static fixed_t gelu(fixed_t x) {
    if (x > fp_from_int(10)) return x;
    if (x < -fp_from_int(10)) return 0;
    fixed_t x3 = fp_mul(fp_mul(x, x), x);
    fixed_t u = fp_mul(GELU_C2, x + fp_mul(GELU_C1, x3));
    return fp_mul(x, fp_sigmoid(u));
}

/* one token through the network; t = its position in the stream. Returns logits. */
static void forward_token(int tok, int sig, int seg, int t, fixed_t *logits) {
    fixed_t x[M_D], h[M_D], qkv[3 * M_D], att[M_D], tmp[4 * M_D], y[M_D];
    static int op_tok = 0;
    if (t == 0) op_tok = tok;
    for (int i = 0; i < M_D; i++)
        x[i] = tok_emb[tok * M_D + i] + sig_emb[sig * M_D + i] + seg_emb[seg * M_D + i] + (M_OP_BCAST ? tok_emb[op_tok * M_D + i] : 0);
    for (int it = 0; it < M_LOOP; it++) {
        int l = it % M_L;
        layernorm(x, LN1_W[l], LN1_B[l], h, M_D);
        bitlinear(h, M_D, 3 * M_D, QKV_W[l], QKV_W_BETA[l], QKV_B[l], qkv);
        fixed_t *q = qkv, *k = qkv + M_D, *v = qkv + 2 * M_D;
        int slot = t % M_W;
        memcpy(kring[it][slot], k, sizeof(fixed_t) * M_D); memcpy(vring[it][slot], v, sizeof(fixed_t) * M_D);
        if (t == 0) { memcpy(kop[it], k, sizeof(fixed_t) * M_D); memcpy(vop[it], v, sizeof(fixed_t) * M_D); }
        int j0 = t - M_W + 1; if (j0 < 0) j0 = 0;
        int use_op = j0 > 0;                               /* OP token outside the window -> still visible */
        for (int hd = 0; hd < M_H; hd++) {
            fixed_t sc[M_W + 1], mx = INT64_MIN; int nk = 0;
            const fixed_t *kk[M_W + 1], *vv[M_W + 1];
            if (use_op) { kk[nk] = kop[it]; vv[nk] = vop[it]; nk++; }
            for (int j = j0; j <= t; j++) { kk[nk] = kring[it][j % M_W]; vv[nk] = vring[it][j % M_W]; nk++; }
            for (int n = 0; n < nk; n++) {
                fixed_t dot = 0;
                for (int d = 0; d < DH; d++) dot += fp_mul(q[hd * DH + d], kk[n][hd * DH + d]);
                sc[n] = fp_mul(dot, ATTN_SCALE);
                if (sc[n] > mx) mx = sc[n];
            }
            fixed_t sum = 0;
            for (int n = 0; n < nk; n++) { sc[n] = fp_safe_exp(sc[n] - mx); sum += sc[n]; }
            for (int d = 0; d < DH; d++) {
                fixed_t o = 0;
                for (int n = 0; n < nk; n++) o += fp_mul(fp_div(sc[n], sum), vv[n][hd * DH + d]);
                att[hd * DH + d] = o;
            }
        }
        bitlinear(att, M_D, M_D, PROJ_W[l], PROJ_W_BETA[l], PROJ_B[l], y);
        for (int i = 0; i < M_D; i++) x[i] += y[i];
        layernorm(x, LN2_W[l], LN2_B[l], h, M_D);
        bitlinear(h, M_D, 4 * M_D, FC1_W[l], FC1_W_BETA[l], FC1_B[l], tmp);
#ifdef M_ACT_RELU
        for (int i = 0; i < 4 * M_D; i++) tmp[i] = tmp[i] > 0 ? tmp[i] : 0;
#else
        for (int i = 0; i < 4 * M_D; i++) tmp[i] = gelu(tmp[i]);
#endif
        bitlinear(tmp, 4 * M_D, M_D, FC2_W[l], FC2_W_BETA[l], FC2_B[l], y);
        for (int i = 0; i < M_D; i++) x[i] += y[i];
    }
    layernorm(x, lnf_w, lnf_b, h, M_D);
    bitlinear(h, M_D, M_VOCAB, head_w, head_w_beta, NULL, logits);
}

static inline int sig_of(int i) { return M_SIG_MOD ? i % M_SIG_MOD : i; }

/* run the stream [OP] a0 b0 r0 a1 b1 r1 ... for n bits; returns the model's result */
static uint64_t run_op(int op_tok, uint64_t a, uint64_t b, int n) {
    fixed_t logits[M_VOCAB];
    uint64_t r = 0;
    forward_token(op_tok, M_SIG_NONE, SEG_OP, 0, logits);
    for (int i = 0; i < n; i++) {
        forward_token(BIT0 + ((a >> i) & 1), sig_of(i), SEG_A, 1 + 3 * i, logits);
        forward_token(BIT0 + ((b >> i) & 1), sig_of(i), SEG_B, 2 + 3 * i, logits);
        int bit = logits[BIT1] > logits[BIT0];
        r |= (uint64_t)bit << i;
        forward_token(BIT0 + bit, sig_of(i), SEG_R, 3 + 3 * i, logits);   /* feed our own output back */
    }
    return r;
}

static uint64_t truth(const char *op, uint64_t a, uint64_t b, int n) {
    uint64_t mask = n == 64 ? ~0ULL : ((1ULL << n) - 1);
    if (!strcmp(op, "and")) return a & b;
    if (!strcmp(op, "or")) return a | b;
    if (!strcmp(op, "xor")) return a ^ b;
    if (!strcmp(op, "add")) return (a + b) & mask;
    if (!strcmp(op, "sub")) return (a - b) & mask;
    if (!strcmp(op, "not")) return (~a) & mask;
    if (!strcmp(op, "shl")) return (a << (b % n)) & mask;
    fprintf(stderr, "unknown op %s\n", op); exit(1);
}


static void model_init_constants(void) {
    ATTN_SCALE = fp_inv_sqrt(fp_from_int(DH));
    EPS = FP_ONE / 100000;                 /* 1e-5 */
    AMAX_MIN = FP_ONE / 100000;
    GELU_C1 = 12586153583616LL;   /* round(0.044715 * 2^48): integer literals, no double anywhere */
    GELU_C2 = 449169076339557LL;  /* round(2*sqrt(2/pi) * 2^48) */
}
#endif
