// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Verilator testbench for bitgpt_uart_rx at the four divisors the port uses
// (434 and 50 for 50 MHz, 104 and 12 for 12 MHz).  Each instance gets its own
// waveform: 300 random bytes back to back at the nominal rate, 300 from a
// sender 2 percent fast, 300 from one 2 percent slow, 200 with random idle
// gaps, then a frame with a low stop bit (one framing error, byte dropped), a
// glitch shorter than the sampling window (nothing), a break of twenty bit
// times (one framing error) and a final good byte.  Bit boundaries are placed
// with a fractional accumulator so the long-run rate is exact.
#include "Vbitgpt_uart_rx_sim_top.h"
#include "verilated.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

static const unsigned DIV[4] = {434, 104, 50, 12};

struct Line {
    std::vector<std::pair<uint64_t, uint8_t>> segs;  // (duration in cycles, level)
    std::vector<uint8_t> expect_bytes;
    int expect_errors = 0;
    double acc = 0.0;
    void hold(double cycles, uint8_t level) {
        double end = acc + cycles;
        uint64_t dur = (uint64_t)std::floor(end) - (uint64_t)std::floor(acc);
        acc = end;
        if (dur) segs.push_back({dur, level});
    }
    void frame(uint8_t b, double bit, bool stop_ok, bool expect) {
        hold(bit, 0);
        for (int i = 0; i < 8; ++i) hold(bit, (b >> i) & 1);
        hold(bit, stop_ok ? 1 : 0);
        if (expect) expect_bytes.push_back(b);
    }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    std::mt19937 rng(2026);
    Line line[4];
    for (int k = 0; k < 4; ++k) {
        const double bit = DIV[k];
        Line& L = line[k];
        L.hold(3 * bit, 1);                                                  // idle
        for (int i = 0; i < 300; ++i) L.frame((uint8_t)rng(), bit, true, true);          // nominal, back to back
        L.hold(2 * bit, 1);
        for (int i = 0; i < 300; ++i) L.frame((uint8_t)rng(), bit * 0.98, true, true);   // sender 2% fast
        L.hold(2 * bit, 1);
        for (int i = 0; i < 300; ++i) L.frame((uint8_t)rng(), bit * 1.02, true, true);   // sender 2% slow
        for (int i = 0; i < 200; ++i) { L.hold((rng() % 5) * bit * 0.37, 1); L.frame((uint8_t)rng(), bit, true, true); }
        L.hold(2 * bit, 1);
        L.frame(0x5a, bit, false, false); L.expect_errors++;                // low stop bit: framing error
        L.hold(2 * bit, 1);
        L.hold(std::floor(bit / 4) > 0 ? std::floor(bit / 4) : 1, 0);       // glitch
        L.hold(2 * bit, 1);
        L.hold(20 * bit, 0); L.expect_errors++;                             // break
        L.hold(2 * bit, 1);
        L.frame(0xa5, bit, true, true);
        L.hold(4 * bit, 1);
    }

    auto* dut = new Vbitgpt_uart_rx_sim_top;
    dut->clk = 0; dut->rst_n = 0; dut->rx = 0xf; dut->eval();
    for (int i = 0; i < 4; ++i) { dut->clk = 1; dut->eval(); dut->clk = 0; dut->eval(); }
    dut->rst_n = 1;

    size_t seg[4] = {0, 0, 0, 0};
    uint64_t left[4];
    uint8_t level[4];
    for (int k = 0; k < 4; ++k) { left[k] = line[k].segs[0].first; level[k] = line[k].segs[0].second; }
    std::vector<uint8_t> got[4];
    int errors[4] = {0, 0, 0, 0};
    uint64_t cycles = 0;
    bool active = true;
    while (active) {
        active = false;
        uint8_t rx = 0;
        for (int k = 0; k < 4; ++k) {
            if (seg[k] < line[k].segs.size()) {
                active = true;
                rx |= (uint8_t)(level[k] << k);
                if (--left[k] == 0 && ++seg[k] < line[k].segs.size()) {
                    left[k] = line[k].segs[seg[k]].first;
                    level[k] = line[k].segs[seg[k]].second;
                }
            } else {
                rx |= (uint8_t)(1u << k);
            }
        }
        dut->rx = rx;
        dut->clk = 1; dut->eval();
        dut->clk = 0; dut->eval();
        cycles++;
        for (int k = 0; k < 4; ++k) {
            if ((dut->rx_valid >> k) & 1) got[k].push_back((uint8_t)(dut->rx_data >> (8 * k)));
            if ((dut->rx_frame_err >> k) & 1) errors[k]++;
        }
    }
    for (int i = 0; i < 20000; ++i) {   // drain: nothing more may arrive
        dut->clk = 1; dut->eval(); dut->clk = 0; dut->eval(); cycles++;
        for (int k = 0; k < 4; ++k) {
            if ((dut->rx_valid >> k) & 1) got[k].push_back((uint8_t)(dut->rx_data >> (8 * k)));
            if ((dut->rx_frame_err >> k) & 1) errors[k]++;
        }
    }

    int fails = 0, bytes = 0, err_total = 0;
    for (int k = 0; k < 4; ++k) {
        const bool ok = got[k] == line[k].expect_bytes && errors[k] == line[k].expect_errors;
        if (!ok) fails++;
        bytes += (int)got[k].size();
        err_total += errors[k];
        size_t first_bad = 0;
        while (first_bad < got[k].size() && first_bad < line[k].expect_bytes.size() &&
               got[k][first_bad] == line[k].expect_bytes[first_bad]) first_bad++;
        printf("divisor %3u: %s bytes=%zu/%zu frame_errors=%d/%d first_mismatch=%zu\n", DIV[k], ok ? "PASS" : "FAIL",
               got[k].size(), line[k].expect_bytes.size(), errors[k], line[k].expect_errors, first_bad);
    }
    printf("UART_RX_TB=%s instances=4 bytes=%d frame_errors=%d fails=%d cycles=%llu\n",
           fails ? "FAIL" : "PASS", bytes, err_total, fails, (unsigned long long)cycles);
    delete dut;
    return fails ? 1 : 0;
}
