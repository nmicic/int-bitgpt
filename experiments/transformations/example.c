// SPDX-License-Identifier: Apache-2.0
/* Compile with -I pointing to either the parent or the generated model. */
#include <stdio.h>
#include <stdlib.h>
#include "fp_math.h"
#include "model_int.h"
#include "bitgpt_model.h"

int main(void) {
    model_init_constants();
    /* The ADD operation token is 10 in this checkpoint. */
    printf("%llu\n", (unsigned long long)run_op(10,62,14,7));
    return 0;
}
