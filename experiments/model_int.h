// SPDX-License-Identifier: Apache-2.0
/* The two experiments share the original GELU export. Build with
 * -Iexperiments before -Iinclude. The FPGA path uses include/model_int.h. */
#ifndef INT_BITGPT_EXPERIMENT_MODEL_H
#define INT_BITGPT_EXPERIMENT_MODEL_H
#include "../models/alu_d32_gelu_s1337.h"
#ifdef M_ACT_RELU
#error "The experiment tables require the GELU checkpoint"
#endif
#endif
