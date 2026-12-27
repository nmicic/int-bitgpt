// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

#include "Vbitgpt_f2_blocks_sim_top.h"
#include "verilated.h"

// The pinned oracle itself supplies every expected value below.  Including it
// rather than a generated table means the lane is compared against the header
// ORACLE.sha256 pins, not against a snapshot of it that could drift.
#include "fp_math.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using u128 = unsigned __int128;
using s128 = __int128;

constexpr uint64_t kFpOne = UINT64_C(1) << 48;
constexpr uint64_t kMaxCycles = UINT64_C(2000000);

uint64_t g_cycles = 0;

void tick(Vbitgpt_f2_blocks_sim_top &dut) {
    dut.clk = 0;
    dut.eval();
    dut.clk = 1;
    dut.eval();
    dut.clk = 0;
    dut.eval();
    ++g_cycles;
}

[[noreturn]] void fail(const std::string &message) {
    std::fprintf(stderr, "F2_BLOCKS=FAIL %s\n", message.c_str());
    std::exit(1);
}

std::string hex128(u128 value) {
    char text[35];
    const uint64_t hi = static_cast<uint64_t>(value >> 64);
    const uint64_t lo = static_cast<uint64_t>(value);
    std::snprintf(text, sizeof(text), "0x%016llx%016llx",
                  static_cast<unsigned long long>(hi),
                  static_cast<unsigned long long>(lo));
    return text;
}

struct LaneResult {
    u128 value = 0;
    bool divide_by_zero = false;
    bool internal_error = false;
    uint64_t latency = 0;
};

LaneResult run_lane(Vbitgpt_f2_blocks_sim_top &dut, uint8_t op,
                    u128 a, u128 b) {
    const uint64_t start = g_cycles;
    dut.lane_req_op = op;
    dut.lane_req_a_lo = static_cast<uint64_t>(a);
    dut.lane_req_a_hi = static_cast<uint64_t>(a >> 64);
    dut.lane_req_b_lo = static_cast<uint64_t>(b);
    dut.lane_req_b_hi = static_cast<uint64_t>(b >> 64);
    dut.lane_req_valid = 1;
    dut.lane_rsp_ready = 1;

    while (true) {
        dut.eval();
        const bool accepted = dut.lane_req_ready;
        tick(dut);
        if (accepted)
            break;
        if (g_cycles - start > kMaxCycles)
            fail("request handshake timeout op=" + std::to_string(op));
    }
    dut.lane_req_valid = 0;

    LaneResult result;
    uint8_t seen = 0;
    while (true) {
        dut.eval();
        if (dut.lane_rsp_valid) {
            const uint8_t index = dut.lane_rsp_limb_index;
            if (index > 7 || (seen & (1u << index)) != 0)
                fail("duplicate or invalid result limb op=" +
                     std::to_string(op));
            result.value |= static_cast<u128>(dut.lane_rsp_limb) <<
                            (16 * index);
            seen |= static_cast<uint8_t>(1u << index);
            result.divide_by_zero |= dut.lane_divide_by_zero;
            result.internal_error |= dut.lane_internal_error;
            const bool last = dut.lane_rsp_last;
            tick(dut);
            if (last)
                break;
        } else {
            tick(dut);
        }
        if (g_cycles - start > kMaxCycles)
            fail("response timeout op=" + std::to_string(op));
    }
    if (seen != 0xff)
        fail("missing result limbs op=" + std::to_string(op));
    result.latency = g_cycles - start;
    return result;
}

void expect_lane(const char *name, const LaneResult &actual, u128 expected,
                 bool expected_divide_by_zero = false) {
    if (actual.value != expected)
        fail(std::string(name) + " expected=" + hex128(expected) +
             " actual=" + hex128(actual.value));
    if (actual.divide_by_zero != expected_divide_by_zero)
        fail(std::string(name) + " divide-by-zero flag mismatch");
    if (actual.internal_error)
        fail(std::string(name) + " raised internal error");
}

// An undefined opcode must be consumed and answered: eight zero limbs with
// rsp_internal_error set and no divide-by-zero.
void expect_rejected(const char *name, const LaneResult &actual) {
    if (actual.value != 0)
        fail(std::string(name) + " rejected request returned data " +
             hex128(actual.value));
    if (actual.divide_by_zero)
        fail(std::string(name) + " rejected request flagged divide-by-zero");
    if (!actual.internal_error)
        fail(std::string(name) + " rejected request did not flag an error");
}

void send_ternary(Vbitgpt_f2_blocks_sim_top &dut, uint8_t code,
                  int8_t activation, bool start, bool last) {
    dut.ternary_valid = 1;
    dut.ternary_code = code;
    dut.ternary_activation = static_cast<uint8_t>(activation);
    dut.ternary_start = start;
    dut.ternary_last = last;
    const uint64_t begin = g_cycles;
    while (true) {
        dut.eval();
        const bool accepted = dut.ternary_ready;
        tick(dut);
        if (accepted)
            break;
        if (g_cycles - begin > 100)
            fail("ternary request timeout");
    }
    dut.ternary_valid = 0;
}

void expect_ternary(Vbitgpt_f2_blocks_sim_top &dut, int32_t expected,
                    bool expected_invalid) {
    dut.eval();
    if (!dut.ternary_result_valid)
        fail("ternary result missing");
    if (static_cast<int32_t>(dut.ternary_result) != expected)
        fail("ternary result mismatch");
    if (static_cast<bool>(dut.ternary_invalid) != expected_invalid)
        fail("ternary invalid flag mismatch");
    tick(dut);
}

// ---------------------------------------------------------------------------
// Memory adapters.  The fit top synthesises both but drives the SPRAM write
// mask as a constant 8'hff and every EBR read enable high, so a byte-lane or
// nibble swap in bitgpt_spram64 could pass the gate.  The SPRAM model drives
// the vendor's X as a poison after every write, so an adapter that published
// DATAOUT for a write would return visibly wrong data here.
// ---------------------------------------------------------------------------

unsigned g_spram_cases = 0;
unsigned g_ebr_cases = 0;
unsigned g_fault_cases = 0;
// The adapter under test reports its footprint: 16384 for the SPRAM gang,
// 5120 for the ECP5 EBR sibling.  Addresses at or above it are bounds faults.
unsigned g_words = 0;

bool out_of_range(uint16_t address) {
    return address >= g_words;
}

void spram_request(Vbitgpt_f2_blocks_sim_top &dut, bool write,
                   uint16_t address, uint64_t data, uint8_t mask) {
    dut.spram_req_valid = 1;
    dut.spram_req_write = write;
    dut.spram_req_address = address;
    dut.spram_req_write_data = data;
    dut.spram_req_write_mask = mask;
    const uint64_t begin = g_cycles;
    while (true) {
        dut.eval();
        const bool accepted = dut.spram_req_ready;
        tick(dut);
        if (accepted)
            break;
        if (g_cycles - begin > 100)
            fail("spram request timeout");
    }
    dut.spram_req_valid = 0;
}

void spram_write(Vbitgpt_f2_blocks_sim_top &dut, uint16_t address,
                 uint64_t data, uint8_t mask) {
    const bool faulting = out_of_range(address);
    spram_request(dut, true, address, data, mask);
    // Writes return nothing.  A response here would publish the poison.  An
    // out-of-range write raises the fault for exactly the cycle after the
    // request; an in-range one never raises it.
    for (int i = 0; i < 3; ++i) {
        dut.eval();
        if (dut.spram_rsp_valid)
            fail("spram published a response for a write");
        if (static_cast<bool>(dut.spram_fault) != (faulting && i == 0))
            fail("spram write fault wrong at address " +
                 std::to_string(address) + " cycle " + std::to_string(i));
        tick(dut);
    }
    ++g_spram_cases;
    if (faulting)
        ++g_fault_cases;
}

uint64_t spram_read(Vbitgpt_f2_blocks_sim_top &dut, uint16_t address) {
    const bool faulting = out_of_range(address);
    spram_request(dut, false, address, 0, 0);
    const uint64_t begin = g_cycles;
    while (true) {
        dut.eval();
        if (dut.spram_rsp_valid) {
            const uint64_t data = dut.spram_rsp_read_data;
            // The fault travels with the response and retires with it.
            if (static_cast<bool>(dut.spram_fault) != faulting)
                fail("spram read fault wrong at address " +
                     std::to_string(address));
            tick(dut);
            dut.eval();
            if (dut.spram_rsp_valid)
                fail("spram response did not retire on rsp_ready");
            if (dut.spram_fault)
                fail("spram fault outlived its response");
            ++g_spram_cases;
            if (faulting)
                ++g_fault_cases;
            return data;
        }
        if (dut.spram_fault)
            fail("spram fault without a response");
        tick(dut);
        if (g_cycles - begin > 100)
            fail("spram read timeout");
    }
}

void expect_word(const std::string &name, uint64_t actual, uint64_t expected) {
    if (actual != expected)
        fail(name + " expected=" + hex128(expected) +
             " actual=" + hex128(actual));
}

void ebr_write(Vbitgpt_f2_blocks_sim_top &dut, uint16_t address,
               uint64_t data) {
    dut.ebr_write_enable = 1;
    dut.ebr_write_address = address;
    dut.ebr_write_data = data;
    tick(dut);
    dut.ebr_write_enable = 0;
    ++g_ebr_cases;
}

uint64_t ebr_read(Vbitgpt_f2_blocks_sim_top &dut, uint16_t address) {
    dut.ebr_read_enable = 1;
    dut.ebr_read_address = address;
    tick(dut);
    dut.ebr_read_enable = 0;
    dut.eval();
    ++g_ebr_cases;
    return dut.ebr_read_data;
}

void run_memory_cases(Vbitgpt_f2_blocks_sim_top &dut) {
    const uint64_t kOnes = UINT64_MAX;
    const uint64_t kPattern = UINT64_C(0x0011223344556677);

    // The footprint the adapter under test reports.  The SPRAM gang answers
    // 16384, so the extremes below are 16383 and 0x2000 exactly as before the
    // ECP5 sibling existed; the 5,120-word EBR sibling gets 5119 and 2560.
    dut.eval();
    g_words = dut.spram_words;
    if (g_words < 2 || g_words > 16384)
        fail("adapter reports an impossible footprint");
    const uint16_t last = static_cast<uint16_t>(g_words - 1);
    const uint16_t middle = static_cast<uint16_t>(g_words / 2);

    // Full-word write-then-read at both address extremes and in the middle;
    // each later write must leave the earlier words alone.
    spram_write(dut, 0, UINT64_C(0xa5a5a5a55a5a5a5a), 0xff);
    spram_write(dut, last, UINT64_C(0x0123456789abcdef), 0xff);
    spram_write(dut, middle, kPattern, 0xff);
    expect_word("spram/word_first", spram_read(dut, 0),
                UINT64_C(0xa5a5a5a55a5a5a5a));
    expect_word("spram/word_last", spram_read(dut, last),
                UINT64_C(0x0123456789abcdef));
    expect_word("spram/word_middle", spram_read(dut, middle), kPattern);

    // Each byte-mask bit alone: exactly that byte changes and no other.
    for (int k = 0; k < 8; ++k) {
        const uint16_t address = static_cast<uint16_t>(0x0100 + k);
        const uint64_t lane = UINT64_C(0xff) << (8 * k);
        spram_write(dut, address, kOnes, 0xff);
        spram_write(dut, address, kPattern, static_cast<uint8_t>(1u << k));
        expect_word("spram/mask_bit" + std::to_string(k),
                    spram_read(dut, address),
                    (kOnes & ~lane) | (kPattern & lane));
    }

    // Byte pairs inside one primitive, one pair across two primitives, and
    // the empty mask, which must write nothing.
    const uint8_t pair_masks[] = {0x03, 0x0c, 0x30, 0xc0, 0x81, 0x00};
    for (const uint8_t mask : pair_masks) {
        const uint16_t address = static_cast<uint16_t>(0x0200 + mask);
        uint64_t lanes = 0;
        for (int k = 0; k < 8; ++k)
            if (mask & (1u << k))
                lanes |= UINT64_C(0xff) << (8 * k);
        spram_write(dut, address, kOnes, 0xff);
        spram_write(dut, address, kPattern, mask);
        expect_word("spram/mask_" + std::to_string(mask),
                    spram_read(dut, address),
                    (kOnes & ~lanes) | (kPattern & lanes));
    }

    // Backpressure: a stalled response must hold valid and stable data, and
    // no new request may be accepted until it retires.
    dut.spram_rsp_ready = 0;
    spram_request(dut, false, middle, 0, 0);
    for (int i = 0; i < 4; ++i) {
        dut.eval();
        if (!dut.spram_rsp_valid)
            fail("spram dropped a stalled response");
        if (dut.spram_rsp_read_data != kPattern)
            fail("spram stalled response data changed");
        if (dut.spram_req_ready)
            fail("spram accepted a request while its response was stalled");
        if (dut.spram_fault)
            fail("spram faulted an in-range stalled read");
        tick(dut);
    }
    dut.spram_rsp_ready = 1;
    dut.eval();
    if (!dut.spram_rsp_valid || dut.spram_rsp_read_data != kPattern)
        fail("spram stalled response lost at release");
    tick(dut);
    dut.eval();
    if (dut.spram_rsp_valid)
        fail("spram response did not retire after the stall");
    ++g_spram_cases;

    // Back-to-back: the next request is accepted in the cycle the previous
    // response retires, the one word per cycle MEMORY.md specifies.
    spram_request(dut, false, 0, 0, 0);
    dut.eval();
    if (!dut.spram_rsp_valid ||
        dut.spram_rsp_read_data != UINT64_C(0xa5a5a5a55a5a5a5a))
        fail("spram first back-to-back response wrong");
    dut.spram_req_valid = 1;
    dut.spram_req_write = 0;
    dut.spram_req_address = last;
    dut.eval();
    if (!dut.spram_req_ready)
        fail("spram refused a request while retiring a response");
    tick(dut);
    dut.spram_req_valid = 0;
    dut.eval();
    if (!dut.spram_rsp_valid ||
        dut.spram_rsp_read_data != UINT64_C(0x0123456789abcdef))
        fail("spram second back-to-back response wrong");
    tick(dut);
    ++g_spram_cases;

    // Bounds faults, only where the adapter has a bound (the ECP5 sibling).
    // The contract keeps the full 14-bit address, so every address the
    // fit top's LFSR can form is driven: the first word past the footprint,
    // the highest address, and one that would alias into the footprint under
    // a modulo instead of a bound.  Out-of-range writes must change nothing;
    // out-of-range reads answer zero with the fault; a stalled out-of-range
    // response holds both.
    if (g_words < 16384) {
        const uint16_t alias = 1024;
        const uint16_t wrapped = static_cast<uint16_t>(g_words + alias);
        const uint64_t kSentinel = UINT64_C(0x5ca1ab1e0ddba11d);
        spram_write(dut, alias, kSentinel, 0xff);
        spram_write(dut, static_cast<uint16_t>(g_words), kOnes, 0xff);
        spram_write(dut, wrapped, kOnes, 0xff);
        spram_write(dut, 16383, kOnes, 0x81);
        expect_word("spram/bounds_alias_intact", spram_read(dut, alias),
                    kSentinel);
        expect_word("spram/bounds_last_intact", spram_read(dut, last),
                    UINT64_C(0x0123456789abcdef));
        expect_word("spram/bounds_read_first_outside",
                    spram_read(dut, static_cast<uint16_t>(g_words)), 0);
        expect_word("spram/bounds_read_top", spram_read(dut, 16383), 0);

        dut.spram_rsp_ready = 0;
        spram_request(dut, false, wrapped, 0, 0);
        for (int i = 0; i < 4; ++i) {
            dut.eval();
            if (!dut.spram_rsp_valid || !dut.spram_fault)
                fail("spram dropped a stalled out-of-range response or its fault");
            if (dut.spram_rsp_read_data != 0)
                fail("spram stalled out-of-range response is not zero");
            if (dut.spram_req_ready)
                fail("spram accepted a request while a faulted response was stalled");
            tick(dut);
        }
        dut.spram_rsp_ready = 1;
        dut.eval();
        if (!dut.spram_rsp_valid || !dut.spram_fault || dut.spram_rsp_read_data != 0)
            fail("spram stalled out-of-range response lost at release");
        tick(dut);
        dut.eval();
        if (dut.spram_rsp_valid || dut.spram_fault)
            fail("spram faulted response did not retire after the stall");
        ++g_spram_cases;
        ++g_fault_cases;
    }

    // EBR bank: write-then-read at the extremes and in the middle.
    ebr_write(dut, 0, UINT64_C(0x1111111122222222));
    ebr_write(dut, 511, UINT64_C(0x3333333344444444));
    ebr_write(dut, 0x155, UINT64_C(0x5555555566666666));
    expect_word("ebr/word_first", ebr_read(dut, 0),
                UINT64_C(0x1111111122222222));
    expect_word("ebr/word_last", ebr_read(dut, 511),
                UINT64_C(0x3333333344444444));
    expect_word("ebr/word_middle", ebr_read(dut, 0x155),
                UINT64_C(0x5555555566666666));

    // read_enable low: the output holds while the address moves.
    dut.ebr_read_enable = 0;
    dut.ebr_read_address = 511;
    tick(dut);
    tick(dut);
    dut.eval();
    expect_word("ebr/read_enable_low", dut.ebr_read_data,
                UINT64_C(0x5555555566666666));
    ++g_ebr_cases;
    expect_word("ebr/read_enable_high", ebr_read(dut, 511),
                UINT64_C(0x3333333344444444));

    // A read and a write to different addresses in the same cycle.
    dut.ebr_write_enable = 1;
    dut.ebr_write_address = 7;
    dut.ebr_write_data = UINT64_C(0x7777777788888888);
    dut.ebr_read_enable = 1;
    dut.ebr_read_address = 0;
    tick(dut);
    dut.ebr_write_enable = 0;
    dut.ebr_read_enable = 0;
    dut.eval();
    expect_word("ebr/simultaneous_read", dut.ebr_read_data,
                UINT64_C(0x1111111122222222));
    ++g_ebr_cases;
    expect_word("ebr/simultaneous_write", ebr_read(dut, 7),
                UINT64_C(0x7777777788888888));
}

// ---------------------------------------------------------------------------
// Oracle-derived parity vectors.
//
// The directed cases above are all points where the lane and the oracle agree
// for structural reasons — safe_exp(0)=1.0 and inv_sqrt(1.0)=1.0 are fixed
// points that hold at any iteration count, and the small rationals divide
// exactly.  They prove the handshakes, not the arithmetic.  These vectors are
// deliberately chosen off those points: negative products whose discarded bits
// distinguish the oracle's arithmetic-shift floor from truncation, divisions
// with non-zero remainders in all four sign combinations, and nonlinear inputs
// that actually exercise the k=14 squaring ladder and the eight Newton steps.
// ---------------------------------------------------------------------------

constexpr uint8_t kOpFpMul = 0;
constexpr uint8_t kOpWideMul = 1;
constexpr uint8_t kOpFpDiv = 2;
constexpr uint8_t kOpWideDiv = 3;
constexpr uint8_t kOpSafeExp = 4;
constexpr uint8_t kOpInvSqrt = 5;

struct Vector {
    std::string name;
    uint8_t op;
    u128 a;
    u128 b;
    u128 expected;
    bool divide_by_zero;
    // The Q16.48 opcodes return a 128-bit result the scheduler consumes as the
    // low 64 bits.  Inside the representable domain the upper half is the sign
    // extension and the full width is checked.  Where the true quotient leaves
    // int64 the oracle's own fp_w_to_i64 narrowing wraps while the lane keeps
    // the exact value, so only the low half is a parity claim.
    bool low_half_only = false;
    // When set, the full 128-bit response is also required to equal this
    // exact value, so a half-width claim still pins what the lane returns.
    bool check_exact = false;
    u128 exact = 0;
};

u128 widen(fixed_t value) {
    return static_cast<u128>(static_cast<s128>(value));
}

// One fixed stream, so the vector set is identical on every host and run.
uint64_t next_raw(uint64_t &state) {
    state = state * UINT64_C(6364136223846793005) +
            UINT64_C(1442695040888963407);
    return state >> 11;
}

// A Q16.48 value in (-limit, +limit) real units, drawn from all 64 state
// bits.  The earlier 53-bit draw could not exceed 2^53 while the span for a
// limit above 16 is larger than that, so every scaled stream vector fell in
// the negative band and the fp_div denominator adjustment never ran.
fixed_t next_scaled(uint64_t &state, int64_t limit) {
    const uint64_t span = static_cast<uint64_t>(limit) * 2u *
                          static_cast<uint64_t>(kFpOne);
    next_raw(state);
    return static_cast<fixed_t>(state % span) -
           static_cast<fixed_t>(limit) * static_cast<fixed_t>(kFpOne);
}

std::vector<Vector> build_vectors() {
    std::vector<Vector> vectors;
    uint64_t state = UINT64_C(0x9e3779b97f4a7c15);

    const auto fp_case = [&](const std::string &label, fixed_t a, fixed_t b) {
        vectors.push_back({label, kOpFpMul, widen(a), widen(b),
                           widen(fp_mul(a, b)), false});
    };
    const auto div_case = [&](const std::string &label, fixed_t a, fixed_t b) {
        vectors.push_back({label, kOpFpDiv, widen(a), widen(b),
                           widen(fp_div(a, b)), false});
    };
    const auto wmul_case = [&](const std::string &label, int64_t a, int64_t b) {
        vectors.push_back({label, kOpWideMul, widen(a), widen(b),
                           static_cast<u128>(fp_w_muls(a, b)), false});
    };
    const auto wdiv_case = [&](const std::string &label, s128 a, s128 b) {
        vectors.push_back({label, kOpWideDiv, static_cast<u128>(a),
                           static_cast<u128>(b),
                           static_cast<u128>(fp_w_divs(a, b)), false});
    };
    const auto exp_case = [&](const std::string &label, fixed_t a) {
        vectors.push_back({label, kOpSafeExp, widen(a), 0,
                           widen(fp_safe_exp(a)), false});
    };
    const auto sqrt_case = [&](const std::string &label, fixed_t a) {
        vectors.push_back({label, kOpInvSqrt, widen(a), 0,
                           widen(fp_inv_sqrt(a)), false});
    };

    // fp_mul: the negative cases below all have non-zero discarded low bits,
    // so a truncating implementation would differ from the oracle's floor.
    fp_case("fp_mul/neg_floor", -(kFpOne / 3), kFpOne / 7);
    fp_case("fp_mul/neg_neg", -(kFpOne * 5 / 9), -(kFpOne * 7 / 11));
    fp_case("fp_mul/tiny", 1, 1);
    fp_case("fp_mul/tiny_neg", -1, static_cast<fixed_t>(3) * kFpOne);
    fp_case("fp_mul/large", static_cast<fixed_t>(181) * kFpOne + 12345,
            static_cast<fixed_t>(-179) * kFpOne - 6789);
    for (int i = 0; i < 8; ++i) {
        fp_case("fp_mul/stream" + std::to_string(i),
                next_scaled(state, 100), next_scaled(state, 100));
    }

    // wide_mul is the 64x64 -> 128 signed product of the low words.
    wmul_case("wide_mul/min_by_neg_one", INT64_MIN, -1);
    wmul_case("wide_mul/max_squared", INT64_MAX, INT64_MAX);
    wmul_case("wide_mul/min_squared", INT64_MIN, INT64_MIN);
    wmul_case("wide_mul/mixed_sign", INT64_MIN, INT64_MAX);
    for (int i = 0; i < 6; ++i) {
        wmul_case("wide_mul/stream" + std::to_string(i),
                  static_cast<int64_t>(next_raw(state)) -
                      static_cast<int64_t>(INT64_C(1) << 52),
                  static_cast<int64_t>(next_raw(state)) -
                      static_cast<int64_t>(INT64_C(1) << 52));
    }

    // fp_div truncates toward zero; every sign combination has a remainder.
    div_case("fp_div/pos_pos", static_cast<fixed_t>(22) * kFpOne / 7,
             static_cast<fixed_t>(13) * kFpOne / 5);
    div_case("fp_div/neg_pos", -(static_cast<fixed_t>(22) * kFpOne / 7),
             static_cast<fixed_t>(13) * kFpOne / 5);
    div_case("fp_div/pos_neg", static_cast<fixed_t>(22) * kFpOne / 7,
             -(static_cast<fixed_t>(13) * kFpOne / 5));
    div_case("fp_div/neg_neg", -(static_cast<fixed_t>(22) * kFpOne / 7),
             -(static_cast<fixed_t>(13) * kFpOne / 5));
    // 3.0 / 2^-24 is exactly 3*2^72: the lane keeps it, the oracle's narrowing
    // wraps it to zero.  The low half is the parity claim; the full response
    // is pinned to the exact quotient so limbs 4-7 are a stated contract.
    vectors.push_back({"fp_div/narrowing_overflow", kOpFpDiv,
                       widen(static_cast<fixed_t>(3) * kFpOne),
                       widen(static_cast<fixed_t>(1) << 24),
                       widen(fp_div(static_cast<fixed_t>(3) * kFpOne,
                                    static_cast<fixed_t>(1) << 24)),
                       false, true, true, static_cast<u128>(3) << 72});
    for (int i = 0; i < 7; ++i) {
        fixed_t denominator = next_scaled(state, 64);
        if (denominator > -kFpOne && denominator < kFpOne)
            denominator += (denominator < 0) ? -kFpOne : kFpOne;
        div_case("fp_div/stream" + std::to_string(i),
                 next_scaled(state, 100), denominator);
    }

    // wide_div is 128-bit truncating signed division, fraction_bits = 0.
    wdiv_case("wide_div/neg_by_neg_one",
              static_cast<s128>(INT64_MIN) * 7, -1);
    wdiv_case("wide_div/remainder_pos_neg",
              (static_cast<s128>(1) << 100) + 12345, -97);
    wdiv_case("wide_div/remainder_neg_pos",
              -((static_cast<s128>(1) << 99) + 6789), 1000003);
    wdiv_case("wide_div/near_equal",
              (static_cast<s128>(1) << 96) + 1, static_cast<s128>(1) << 96);
    for (int i = 0; i < 6; ++i) {
        const s128 numerator =
            (static_cast<s128>(static_cast<int64_t>(next_raw(state))) << 40) ^
            static_cast<s128>(next_raw(state));
        int64_t denominator = static_cast<int64_t>(next_raw(state)) - 4096;
        if (denominator == 0)
            denominator = 7;
        wdiv_case("wide_div/stream" + std::to_string(i), numerator,
                  denominator);
    }

    // safe_exp: both clamp boundaries plus values that run the full ladder.
    exp_case("safe_exp/half", kFpOne / 2);
    exp_case("safe_exp/neg_half", -(kFpOne / 2));
    exp_case("safe_exp/two_and_three_quarters",
             static_cast<fixed_t>(11) * kFpOne / 4);
    exp_case("safe_exp/neg_three_eighths",
             -(static_cast<fixed_t>(25) * kFpOne / 8));
    exp_case("safe_exp/near_clamp", static_cast<fixed_t>(19) * kFpOne / 2);
    exp_case("safe_exp/at_clamp", static_cast<fixed_t>(10) * kFpOne);
    exp_case("safe_exp/above_clamp",
             static_cast<fixed_t>(21) * kFpOne / 2);
    exp_case("safe_exp/below_clamp",
             -(static_cast<fixed_t>(21) * kFpOne / 2));
    exp_case("safe_exp/neg_near_clamp",
             -(static_cast<fixed_t>(39) * kFpOne / 4));
    exp_case("safe_exp/at_neg_clamp", -(static_cast<fixed_t>(10) * kFpOne));
    for (int i = 0; i < 4; ++i)
        exp_case("safe_exp/stream" + std::to_string(i),
                 next_scaled(state, 9));

    // inv_sqrt: away from the 1.0 fixed point, spanning both scaling branches.
    sqrt_case("inv_sqrt/two", static_cast<fixed_t>(2) * kFpOne);
    sqrt_case("inv_sqrt/quarter", kFpOne / 4);
    sqrt_case("inv_sqrt/three_point_seven",
              static_cast<fixed_t>(37) * kFpOne / 10);
    sqrt_case("inv_sqrt/thousand", static_cast<fixed_t>(1000) * kFpOne);
    sqrt_case("inv_sqrt/milli", kFpOne / 1000);
    sqrt_case("inv_sqrt/small_normal", static_cast<fixed_t>(1) << 22);
    for (int i = 0; i < 5; ++i) {
        fixed_t value = static_cast<fixed_t>(
            next_raw(state) % (static_cast<uint64_t>(kFpOne) * 500u));
        if (value < (static_cast<fixed_t>(1) << 22))
            value += static_cast<fixed_t>(1) << 22;
        sqrt_case("inv_sqrt/stream" + std::to_string(i), value);
    }

    // The zero denominator must raise the flag on both divide widths.
    vectors.push_back({"fp_div/zero_denominator", kOpFpDiv,
                       widen(static_cast<fixed_t>(7) * kFpOne), 0, 0, true});
    vectors.push_back({"wide_div/zero_denominator", kOpWideDiv,
                       widen(INT64_MIN), 0, 0, true});

    return vectors;
}

struct Spread {
    uint64_t low = UINT64_MAX;
    uint64_t high = 0;
    void observe(uint64_t value) {
        if (value < low)
            low = value;
        if (value > high)
            high = value;
    }
};

}  // namespace

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    Vbitgpt_f2_blocks_sim_top dut;
    dut.clk = 0;
    dut.rst_n = 0;
    dut.lane_req_valid = 0;
    dut.lane_rsp_ready = 1;
    dut.ternary_valid = 0;
    dut.ternary_result_ready = 1;
    dut.spram_req_valid = 0;
    dut.spram_rsp_ready = 1;
    dut.ebr_read_enable = 0;
    dut.ebr_write_enable = 0;
    for (int i = 0; i < 4; ++i)
        tick(dut);
    dut.rst_n = 1;
    tick(dut);

    send_ternary(dut, 1, 3, true, false);
    send_ternary(dut, 2, 4, false, false);
    send_ternary(dut, 0, 99, false, true);
    expect_ternary(dut, -1, false);
    send_ternary(dut, 3, 7, true, true);
    expect_ternary(dut, 0, true);
    // Code 11 in the middle of a sequence must poison the result even when
    // valid codes follow it, and in_start must clear the sticky flag.
    send_ternary(dut, 1, 5, true, false);
    send_ternary(dut, 3, 9, false, false);
    send_ternary(dut, 1, 2, false, false);
    send_ternary(dut, 2, 1, false, true);
    expect_ternary(dut, 6, true);
    send_ternary(dut, 2, 4, true, false);
    send_ternary(dut, 1, 11, false, true);
    expect_ternary(dut, 7, false);

    run_memory_cases(dut);

    const u128 fp_one = static_cast<u128>(kFpOne);
    const u128 fp_one_and_half = fp_one + (fp_one >> 1);
    const u128 fp_two = fp_one << 1;
    const u128 fp_three = fp_one * 3;

    const LaneResult fp_mul = run_lane(dut, 0, fp_one_and_half, fp_two);
    expect_lane("fp_mul", fp_mul, fp_three);

    const LaneResult wide_mul = run_lane(
        dut, 1, static_cast<u128>(static_cast<s128>(-7)),
        static_cast<u128>(static_cast<s128>(9)));
    expect_lane("wide_mul", wide_mul,
                static_cast<u128>(static_cast<s128>(-63)));

    const LaneResult fp_div = run_lane(dut, 2, fp_three, fp_two);
    expect_lane("fp_div", fp_div, fp_one_and_half);

    const LaneResult wide_div = run_lane(
        dut, 3, static_cast<u128>(static_cast<s128>(-100)),
        static_cast<u128>(static_cast<s128>(32)));
    expect_lane("wide_div", wide_div,
                static_cast<u128>(static_cast<s128>(-3)));

    const LaneResult safe_exp_zero = run_lane(dut, 4, 0, 0);
    expect_lane("safe_exp_zero", safe_exp_zero, fp_one);

    const LaneResult safe_exp_low = run_lane(
        dut, 4,
        static_cast<u128>(static_cast<s128>(-11) *
                          static_cast<s128>(kFpOne)),
        0);
    expect_lane("safe_exp_low", safe_exp_low, 0);

    const LaneResult inv_sqrt_one = run_lane(dut, 5, fp_one, 0);
    expect_lane("inv_sqrt_one", inv_sqrt_one, fp_one);

    const LaneResult divide_zero = run_lane(dut, 2, fp_one, 0);
    expect_lane("divide_zero", divide_zero, 0, true);

    // Opcodes 6 and 7 are undefined.  The lane must consume them, answer
    // with eight zero limbs flagged rsp_internal_error, and then accept the
    // next legal request; an earlier version parked with req_ready low.
    const LaneResult illegal_six = run_lane(dut, 6, fp_one, fp_two);
    expect_rejected("illegal_op6", illegal_six);
    const LaneResult illegal_seven = run_lane(dut, 7, fp_three, 0);
    expect_rejected("illegal_op7", illegal_seven);
    const LaneResult after_reject = run_lane(dut, 0, fp_one_and_half, fp_two);
    expect_lane("fp_mul_after_reject", after_reject, fp_three);

    const std::vector<Vector> vectors = build_vectors();
    Spread exp_spread;
    Spread sqrt_spread;
    Spread div_spread;
    for (const Vector &vector : vectors) {
        const LaneResult actual =
            run_lane(dut, vector.op, vector.a, vector.b);
        const u128 mask = vector.low_half_only
                              ? static_cast<u128>(UINT64_MAX)
                              : ~static_cast<u128>(0);
        if ((actual.value & mask) != (vector.expected & mask))
            fail(vector.name + " expected=" + hex128(vector.expected & mask) +
                 " actual=" + hex128(actual.value & mask));
        if (vector.check_exact && actual.value != vector.exact)
            fail(vector.name + " exact expected=" + hex128(vector.exact) +
                 " actual=" + hex128(actual.value));
        if (actual.divide_by_zero != vector.divide_by_zero)
            fail(vector.name + " divide-by-zero flag mismatch");
        if (actual.internal_error)
            fail(vector.name + " raised internal error");
        if (vector.op == kOpSafeExp)
            exp_spread.observe(actual.latency);
        else if (vector.op == kOpInvSqrt)
            sqrt_spread.observe(actual.latency);
        else if (vector.op == kOpFpDiv && !vector.divide_by_zero)
            div_spread.observe(actual.latency);
    }

    // The latency table in F2_FIT.md is sampled from the directed cases above;
    // these are the measured spreads the cycle model has to budget against.
    std::printf(
        "F2_PARITY=PASS vectors=%zu oracle=fp_math.h "
        "safe_exp_min=%llu safe_exp_max=%llu "
        "inv_sqrt_min=%llu inv_sqrt_max=%llu "
        "fp_div_min=%llu fp_div_max=%llu cycles\n",
        vectors.size(),
        static_cast<unsigned long long>(exp_spread.low),
        static_cast<unsigned long long>(exp_spread.high),
        static_cast<unsigned long long>(sqrt_spread.low),
        static_cast<unsigned long long>(sqrt_spread.high),
        static_cast<unsigned long long>(div_spread.low),
        static_cast<unsigned long long>(div_spread.high));

    std::printf("F2_MEMORY=PASS spram_cases=%u ebr_cases=%u words=%u "
                "fault_cases=%u\n",
                g_spram_cases, g_ebr_cases, g_words, g_fault_cases);

    std::printf(
        "F2_BLOCKS=PASS fp_mul=%llu wide_mul=%llu fp_div=%llu "
        "wide_div=%llu safe_exp_zero=%llu safe_exp_low=%llu "
        "inv_sqrt_one=%llu divide_zero=%llu illegal_op=%llu cycles\n",
        static_cast<unsigned long long>(fp_mul.latency),
        static_cast<unsigned long long>(wide_mul.latency),
        static_cast<unsigned long long>(fp_div.latency),
        static_cast<unsigned long long>(wide_div.latency),
        static_cast<unsigned long long>(safe_exp_zero.latency),
        static_cast<unsigned long long>(safe_exp_low.latency),
        static_cast<unsigned long long>(inv_sqrt_one.latency),
        static_cast<unsigned long long>(divide_zero.latency),
        static_cast<unsigned long long>(illegal_six.latency));
    dut.final();
    return 0;
}
