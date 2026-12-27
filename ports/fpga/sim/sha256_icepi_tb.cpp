// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Verilator testbench for bitgpt_sha256_icepi_top: decodes the UART line the
// design sends after hashing the ROM image and requires it to be the pinned
// digest with verdict P and flags 0, for several consecutive runs; also
// checks the heartbeat and verdict LEDs.  Build with -GREPEAT_LOG2 and
// -GHEARTBEAT_BIT small enough to simulate.
#include "Vbitgpt_sha256_icepi_top.h"
#include "verilated.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) {
        fprintf(stderr, "usage: sha256_icepi_tb <expected-digest-hex> [clks_per_bit] [lines]\n");
        return 2;
    }
    const std::string expect = std::string(argv[1]) + " P 0";
    const uint64_t cpb = argc > 2 ? strtoull(argv[2], nullptr, 10) : 434;
    const int want = argc > 3 ? atoi(argv[3]) : 3;

    auto* dut = new Vbitgpt_sha256_icepi_top;
    dut->clk = 0;
    dut->eval();

    uint64_t cycles = 0, first_line = 0;
    int seen = 0, good = 0, framing = 0, led0_toggles = 0, led0_prev = -1;
    int ustate = 0, nbit = 0;
    uint64_t bit0 = 0;
    uint8_t ch = 0;
    std::string line;
    const uint64_t LIMIT = 60000000ULL;

    while (cycles < LIMIT && seen < want) {
        dut->clk = 1; dut->eval();
        dut->clk = 0; dut->eval();
        cycles++;
        const int tx = dut->usb_tx;
        const int led0 = dut->led & 1;
        if (led0_prev >= 0 && led0 != led0_prev) led0_toggles++;
        led0_prev = led0;
        switch (ustate) {
        case 0:
            if (!tx) { ustate = 1; bit0 = cycles; nbit = 0; ch = 0; }
            break;
        case 1: {
            const uint64_t t = cycles - bit0;
            if (t == cpb / 2) {
                if (tx) ustate = 0;                       // glitch, not a start bit
            } else if (nbit < 8 && t == cpb / 2 + cpb * (uint64_t)(nbit + 1)) {
                ch |= (uint8_t)(tx << nbit);
                nbit++;
            } else if (t == cpb / 2 + cpb * 9) {
                if (!tx) framing++;
                if (ch == '\n') {
                    while (!line.empty() && line.back() == '\r') line.pop_back();
                    const bool ok = (line == expect);
                    seen++; good += ok;
                    if (!first_line) first_line = cycles;
                    printf("line %d %s: %s\n", seen, ok ? "ok " : "BAD", line.c_str());
                    line.clear();
                } else {
                    line.push_back((char)ch);
                }
                ustate = 2;
            }
            break;
        }
        default:
            if (tx) ustate = 0;
            break;
        }
    }
    const int led_pass = (dut->led >> 2) & 1, led_fail = (dut->led >> 3) & 1;
    const bool pass = seen == want && good == want && framing == 0 &&
                      led0_toggles >= 2 && led_pass == 1 && led_fail == 0;
    printf("ICEPI_TB=%s lines=%d good=%d framing_errors=%d heartbeat_toggles=%d "
           "led_pass=%d led_fail=%d first_line_cycle=%llu cycles=%llu clks_per_bit=%llu\n",
           pass ? "PASS" : "FAIL", seen, good, framing, led0_toggles, led_pass, led_fail,
           (unsigned long long)first_line, (unsigned long long)cycles,
           (unsigned long long)cpb);
    delete dut;
    return pass ? 0 : 1;
}
