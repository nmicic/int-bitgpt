// SPDX-License-Identifier: Apache-2.0
/* Reuse the original 240-case generator and autonomous screen. */
#define main screen_all_masks
#include "n1d_screen.c"
#undef main

static void apply_mask_77(void) {
    for (int k = 0; k < 12; ++k)
        if ((77 >> k) & 1) head_w[U_IDX[k]] = U_VAL[k];
}

/* Replay 123 + 55. Force just the feedback at bit 6 and read bit 7.
 * The ordinary inference runs below never override a prediction. */
static int last_bit(int feedback) {
    fixed_t logits[M_VOCAB];
    forward_token(10, M_SIG_NONE, SEG_OP, 0, logits);
    for (int i = 0; i < 8; ++i) {
        forward_token(BIT0 + ((123 >> i) & 1), sig_of(i), SEG_A, 3*i + 1, logits);
        forward_token(BIT0 + ((55 >> i) & 1), sig_of(i), SEG_B, 3*i + 2, logits);
        int bit = logits[BIT1] > logits[BIT0];
        if (i == 7) return bit;
        if (i == 6) {
            if (bit != 1) return -1;
            bit = feedback;
        }
        forward_token(BIT0 + bit, sig_of(i), SEG_R, 3*i + 3, logits);
    }
    return -1;
}

int main(int argc, char **argv) {
    const int widths[] = {7, 8, 16, 32};
    uint64_t parent[4];
    model_init_constants();
    if (argc == 2 && !strcmp(argv[1], "--repeat")) {
        /* Check the replay against autonomous predictions on every batch. */
        apply_mask_77();
        for (int i = 0; i <= 128; ++i) {
            gen_cases();
            printf("%d\n", screen());
        }
        return fflush(stdout) || ferror(stdout) ? 2 : 0;
    }
    if (argc != 1) return 2;
    gen_cases();
    if (screen() != -1) {
        fprintf(stderr, "The parent failed the original battery.\n");
        return 2;
    }
    for (int i = 0; i < 4; ++i)
        parent[i] = run_op(10, 123, 55, widths[i]);
    apply_mask_77();
    int failure = screen();
    if (failure != -1) {
        fprintf(stderr, "Mask 77 unexpectedly failed case %d.\n", failure);
        return 1;
    }
    printf("Mask 77 passed all %d cases. Now add 123 and 55.\n", NC);
    puts("Bits  Expected  Parent  Mask 77");
    for (int i = 0; i < 4; ++i) {
        uint64_t edited = run_op(10, 123, 55, widths[i]);
        uint64_t expected = (123 + 55) & ((1ULL << widths[i]) - 1);
        printf("%4d  %8llu  %6llu  %7llu\n", widths[i],
               (unsigned long long)expected, (unsigned long long)parent[i],
               (unsigned long long)edited);
        if (parent[i] != expected || edited != 114) return 1;
    }
    int predicted = last_bit(1), corrected = last_bit(0);
    printf("8-bit replay: feeding back 1 at bit 6 gives %d at bit 7. "
           "Feeding back the correct 0 gives %d.\n", predicted, corrected);
    if (predicted != 0 || corrected != 1) return 1;
    return 0;
}
