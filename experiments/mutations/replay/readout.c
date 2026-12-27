// SPDX-License-Identifier: Apache-2.0
/* Recompute the readout study from real streams using the stored GELU model.
 * See README.md for the difference between this check and the original runs.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include "fp_math.h"
#define M_CONST
#include "model_int.h"
#define E2_CAPTURE
#include "bitgpt_model.h"

_Static_assert(M_D == 32 && M_SIG_MOD == 4 && M_LOOP == 3 && M_W == 6 &&
               M_VOCAB == 17 && M_NOPS == 5, "unexpected model");
static const int col[6] = {10,11,22,23,25,26};
static int wrong[4096], changed[4096], first[4096], nrows;
static fixed_t L[M_VOCAB];

static void require(int ok, const char *why) {
    if (!ok) { fprintf(stderr, "%s\n", why); exit(2); }
}

/* The final linear layer has no bias. Its input and scale do not depend on
 * its weights. Rebuild all 64 choices for either row from the captured input. */
static void outputs(int row, fixed_t result[64]) {
    const int8_t *weights = head_w + M_D * row;
    int acc[64] = {0};
    for (int j=0; j<M_D; ++j) acc[0] += e2_cap_xq[j] * weights[j];
    for (int k=0; k<6; ++k) {
        int delta = -2 * e2_cap_xq[col[k]] * weights[col[k]];
        for (int m=0; m<(1<<k); ++m) acc[m+(1<<k)] = acc[m] + delta;
    }
    const int64_t bound = INT64_MAX / (M_D * 128);
    require(e2_cap_scale >= -bound && e2_cap_scale <= bound, "scale outside exact product range");
    for (int m=0; m<64; ++m) result[m] = acc[m] * e2_cap_scale;
    require(result[0] == L[row], "parent logit mismatch");
}

static void score(int want, int test) {
    fixed_t zero[64], one[64];
    outputs(BIT0,zero);
    outputs(BIT1,one);
    require((one[0]>zero[0]) == want, "parent answer mismatch");
    if (test < 0) ++nrows;
    for (int hi=0; hi<64; ++hi) for (int lo=0; lo<64; ++lo) {
        int mask = hi*64+lo;
        int miss = (one[hi] > zero[lo]) != want;
        if (test < 0) {
            wrong[mask] += miss;
            changed[mask] += (one[hi]!=one[0] || zero[lo]!=zero[0]);
        } else if (miss && first[mask] == -1) first[mask] = test;
    }
}

/* Supply correct prior bits. On a battery input, the first divergent bit
 * is also the first failure under autonomous execution. */
static void stream(int op, int width, uint64_t a, uint64_t b, int test) {
    uint64_t r = truth(M_OP_NAMES[op],a,b,width);
    forward_token(M_OP_IDS[op],M_SIG_NONE,SEG_OP,0,L);
    for (int i=0; i<width; ++i) {
        int want = (int)((r>>i)&1);
        forward_token(BIT0+((a>>i)&1),sig_of(i),SEG_A,3*i+1,L);
        forward_token(BIT0+((b>>i)&1),sig_of(i),SEG_B,3*i+2,L);
        if (test>=0 || i==width-1) score(want,test);
        if (i<width-1) forward_token(BIT0+want,sig_of(i),SEG_R,3*i+3,L);
    }
}

static uint64_t seed = UINT64_C(0x9E3779B97F4A7C15);
static uint64_t next_bits(void) {
    seed ^= seed<<13; seed ^= seed>>7; seed ^= seed<<17;
    return seed;
}

static void run_battery(void) {
    for (int m=0; m<4096; ++m) first[m]=-1;
    int test=0;
    for (int n=8; n<=32; n*=2) for (int op=0; op<M_NOPS; ++op)
        for (int trial=0; trial<16; ++trial) {
            uint64_t mask=(UINT64_C(1)<<n)-1;
            uint64_t a=next_bits()&mask;
            uint64_t b=next_bits()&mask;
            stream(op,n,a,b,test++);
        }
    require(test==240,"battery size");
}

int main(int argc, char **argv) {
    model_init_constants();
    for (int k=0;k<6;++k) {
        int x=head_w[M_D*BIT0+col[k]], y=head_w[M_D*BIT1+col[k]];
        require(x && x==-y,"unexpected edit domain");
    }
    if (argc == 2 && !strcmp(argv[1], "--repeat")) {
        /* Continue the same generator after the original 240 cases. */
        for (int batch = 0; batch <= 128; ++batch) {
            run_battery();
            for (int m = 0; m < 4096; ++m)
                printf("%d%c", first[m], m == 4095 ? '\n' : ',');
        }
        return fflush(stdout) || ferror(stdout) ? 2 : 0;
    }
    require(argc == 1, "expected no arguments or --repeat");
    run_battery();

    for (int op=0; op<M_NOPS; ++op) {
        int add=!strcmp(M_OP_NAMES[op],"add"), sub=!strcmp(M_OP_NAMES[op],"sub");
        for (int n=1; n<=5; ++n) for (int a=0; a<(1<<n); ++a)
            for (int b=0; b<(1<<n); ++b) stream(op,n,a,b,-1);
        /* Six operand columns cover the visible suffix. If the partial
         * column needs an incoming carry or borrow, create it one bit lower.
         * Move phase 0 four bits up when that extra position is needed. */
        for (int p=0; p<4; ++p) for (int carry=0; carry<=(add||sub); ++carry) {
            int offset = carry && p==0 ? 4 : p;
            unsigned low = carry ? 1u<<(offset-1) : 0;
            for (unsigned a=0; a<64; ++a) for (unsigned b=0; b<64; ++b)
                stream(op,offset+6,(a<<offset)|(add ? low : 0),(b<<offset)|low,-1);
        }
    }
    require(nrows==121508,"row count");
    puts("mask,wrong_decisions,changed_logit_rows,fail_case");
    for (int m=0; m<4096; ++m)
        printf("%d,%d,%d,%d\n",m,wrong[m],changed[m],first[m]);
    return fflush(stdout) || ferror(stdout) ? 2 : 0;
}
