// SPDX-License-Identifier: Apache-2.0
/* Run one unsigned operation on the compiled checkpoint. */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fp_math.h"
#include "model_int.h"
#include "bitgpt_model.h"

#ifdef M_ACT_RELU
#define PROFILE "ReLU"
#else
#define PROFILE "GELU"
#endif

static int decimal(const char *text, uint64_t *value) {
    if (!text[0] || text[strspn(text, "0123456789")]) return 0;
    errno = 0;
    uintmax_t n = strtoumax(text, NULL, 10);
    if (errno || n > UINT64_MAX) return 0;
    *value = (uint64_t)n;
    return 1;
}

int main(int argc, char **argv) {
    int op = 0;
    uint64_t bits, a, b;
    if (argc == 5)
        while (op < M_NOPS && strcmp(M_OP_NAMES[op], argv[1])) ++op;
    if (argc != 5 || op == M_NOPS || !decimal(argv[2], &bits) ||
        bits < 1 || bits > 64 || !decimal(argv[3], &a) || !decimal(argv[4], &b)) {
        fprintf(stderr, "Usage: %s and|or|xor|add|sub BITS A B\n"
                        "Use 1 to 64 bits and unsigned decimal operands.\n", argv[0]);
        return 2;
    }
    if (bits < 64 && ((a | b) >> bits)) {
        fprintf(stderr, "Both operands must fit in the requested width.\n");
        return 2;
    }
    model_init_constants();
    uint64_t result = run_op(M_OP_IDS[op], a, b, (int)bits);
    uint64_t expected = truth(M_OP_NAMES[op], a, b, (int)bits);
    printf("%s  %" PRIu64 "-bit %s(%" PRIu64 ", %" PRIu64 ") = %" PRIu64 "\n",
           PROFILE, bits, M_OP_NAMES[op], a, b, result);
    if (result != expected) {
        fprintf(stderr, "Arithmetic reference gave %" PRIu64 ".\n", expected);
        return 1;
    }
    return 0;
}
