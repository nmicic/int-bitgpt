// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Engine parity: drives every vector of the file written by
// ports/fpga/tools/fpga_vectors.c (which computed each expected value with the
// pinned oracle headers) through the engine's command and debug ports and
// compares the engine's answers.  Every line must be consumed: a blank,
// malformed, missing or extra line fails the run.  The file's header names
// the phase (F<n>_VECTORS) and the verdict line echoes it (F<n>_PARITY=...).

#include "Vbitgpt_engine_sim_top.h"
#include "verilated.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr uint64_t kMaxCycles = UINT64_C(4000000);
constexpr uint8_t kCmdLane = 1, kCmdRound = 2, kCmdLayerNorm = 3, kCmdQuantize = 4, kCmdMatvec = 5;
constexpr uint8_t kCmdAttention = 6, kCmdToken = 8, kCmdRun = 9;
constexpr uint8_t kSpaceFootprint = 0, kSpaceA = 1, kSpaceN = 2, kSpaceQ = 3, kSpaceS = 4;
constexpr uint8_t kFaultLane = 1, kFaultDiv0 = 2, kFaultShape = 3, kFaultTernary = 4;
// where a matvec vector's weights and bias are placed in the footprint
constexpr uint32_t kMatvecWBase = 0, kMatvecBiasBase = 2048;
constexpr uint32_t kArenaAWords = 512, kArenaSWords = 64;
// the F5 geography (MEMORY.md): the K/V ring area of the footprint and the arena homes of q, k, v, att, logits
constexpr uint32_t kKringBase = 3358, kVringBase = 3934, kKopBase = 4510, kVopBase = 4606, kRingEnd = 4702;
constexpr uint32_t kRingWords = kRingEnd - kKringBase;
constexpr uint32_t kQBase = 64, kKBase = 96, kVBase = 128, kAttBase = 160, kLogitsBase = 16;
constexpr uint32_t kD = 32, kVocab = 17, kWindow = 6, kLoop = 3;
constexpr size_t kImageBytes = 27312, kImageHeaderBytes = 448, kPayloadWords = 3358;
constexpr uint64_t kAttnScale = UINT64_C(0x0000400000000000);   // the attention unit's constant: 2^46, a >> 2
constexpr uint64_t kTokenCycles = UINT64_C(8000000);            // completion budget per token of a TOKEN or RUN

std::string g_tag = "ENGINE";   // the vector file's phase, once its header is read

uint64_t g_cycles = 0;
std::string g_current;

void tick(Vbitgpt_engine_sim_top &dut) {
    dut.clk = 0;
    dut.eval();
    dut.clk = 1;
    dut.eval();
    dut.clk = 0;
    dut.eval();
    ++g_cycles;
}

[[noreturn]] void fail(const std::string &message) {
    std::fprintf(stderr, "%s_PARITY=FAIL vector=%s %s\n", g_tag.c_str(), g_current.c_str(), message.c_str());
    std::exit(1);
}

std::string hex64(uint64_t v) {
    char text[19];
    std::snprintf(text, sizeof text, "0x%016" PRIx64, v);
    return text;
}

uint64_t parse_hex64(const std::string &s) {
    if (s.size() != 16) fail("bad hex64 field '" + s + "'");
    return std::strtoull(s.c_str(), nullptr, 16);
}

void parse_hex128(const std::string &s, uint64_t &hi, uint64_t &lo) {
    if (s.size() != 32) fail("bad hex128 field '" + s + "'");
    hi = std::strtoull(s.substr(0, 16).c_str(), nullptr, 16);
    lo = std::strtoull(s.substr(16).c_str(), nullptr, 16);
}

std::vector<std::string> split(const std::string &s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) { out.push_back(cur); cur.clear(); } else cur.push_back(c);
    }
    out.push_back(cur);
    return out;
}

// "tag:v,v,v" or "tag:-"
std::vector<uint64_t> parse_vec(const std::string &field, const char *tag, size_t n, bool allow_none) {
    const std::string prefix = std::string(tag) + ":";
    if (field.compare(0, prefix.size(), prefix) != 0) fail("expected field " + prefix + " got '" + field + "'");
    const std::string body = field.substr(prefix.size());
    if (body == "-") {
        if (!allow_none) fail("field " + prefix + " must not be absent");
        return {};
    }
    std::vector<uint64_t> out;
    for (const std::string &item : split(body, ',')) out.push_back(parse_hex64(item));
    if (out.size() != n) fail("field " + prefix + " has " + std::to_string(out.size()) + " values, expected " + std::to_string(n));
    return out;
}

struct CmdResult {
    uint64_t lo = 0, hi = 0, aux = 0, cycles = 0;
    bool fault = false, degenerate = false;
    uint8_t fault_code = 0;
};

CmdResult run_cmd(Vbitgpt_engine_sim_top &dut, uint8_t kind, uint8_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                  uint64_t limit = kMaxCycles) {
    const uint64_t start = g_cycles;
    dut.cmd_kind = kind;
    dut.cmd_op = op;
    dut.cmd_arg0 = a0;
    dut.cmd_arg1 = a1;
    dut.cmd_arg2 = a2;
    dut.cmd_arg3 = a3;
    dut.cmd_valid = 1;
    while (true) {
        dut.eval();
        const bool accepted = dut.cmd_ready;
        tick(dut);
        if (accepted) break;
        if (g_cycles - start > limit) fail("command accept timeout");
    }
    dut.cmd_valid = 0;
    while (true) {
        dut.eval();
        if (dut.cmd_done) break;
        tick(dut);
        if (g_cycles - start > limit) fail("command completion timeout");
    }
    CmdResult r;
    r.lo = dut.cmd_result_lo;
    r.hi = dut.cmd_result_hi;
    r.aux = dut.cmd_aux;
    r.cycles = dut.cmd_cycles;
    r.fault = dut.cmd_fault;
    r.fault_code = dut.cmd_fault_code;
    r.degenerate = dut.cmd_degenerate;
    tick(dut);
    if (dut.busy) fail("engine still busy after done");
    return r;
}

void dbg_write(Vbitgpt_engine_sim_top &dut, uint8_t space, uint32_t address, uint64_t data) {
    const uint64_t start = g_cycles;
    dut.dbg_space = space;
    dut.dbg_address = address;
    dut.dbg_wdata = data;
    dut.dbg_write = 1;
    dut.dbg_valid = 1;
    while (true) {
        dut.eval();
        const bool accepted = dut.dbg_ready;
        tick(dut);
        if (accepted) break;
        if (g_cycles - start > kMaxCycles) fail("debug write accept timeout");
    }
    dut.dbg_valid = 0;
    while (true) {
        dut.eval();
        if (dut.dbg_done) break;
        tick(dut);
        if (g_cycles - start > kMaxCycles) fail("debug write completion timeout");
    }
    tick(dut);
}

uint64_t dbg_read(Vbitgpt_engine_sim_top &dut, uint8_t space, uint32_t address) {
    const uint64_t start = g_cycles;
    dut.dbg_space = space;
    dut.dbg_address = address;
    dut.dbg_write = 0;
    dut.dbg_valid = 1;
    while (true) {
        dut.eval();
        const bool accepted = dut.dbg_ready;
        tick(dut);
        if (accepted) break;
        if (g_cycles - start > kMaxCycles) fail("debug read accept timeout");
    }
    dut.dbg_valid = 0;
    while (true) {
        dut.eval();
        if (dut.dbg_done) break;
        tick(dut);
        if (g_cycles - start > kMaxCycles) fail("debug read completion timeout");
    }
    const uint64_t value = dut.dbg_rdata;
    tick(dut);
    return value;
}

struct Span {
    uint64_t min = UINT64_MAX, max = 0;
    long count = 0;
    void add(uint64_t v) { if (v < min) min = v; if (v > max) max = v; ++count; }
};

std::map<std::string, Span> g_spans;

void expect_eq(const char *what, uint64_t actual, uint64_t expected) {
    if (actual != expected) fail(std::string(what) + " expected=" + hex64(expected) + " actual=" + hex64(actual));
}

void expect_no_fault(const CmdResult &r) {
    if (r.fault) fail("unexpected fault code=" + std::to_string(r.fault_code));
}

// ---- F5: the model image in the footprint and the K/V ring area ----
std::vector<uint64_t> g_image;    // the payload words of model_image.bin, footprint 0..3357
bool g_image_loaded = false;      // the footprint currently holds them (ln/matvec vectors overwrite low words)
uint32_t g_salt = 0;              // per-vector canary salt
long g_faults = 0;

void ensure_image(Vbitgpt_engine_sim_top &dut) {
    if (g_image_loaded) return;
    for (size_t w = 0; w < g_image.size(); ++w) dbg_write(dut, kSpaceFootprint, static_cast<uint32_t>(w), g_image[w]);
    g_image_loaded = true;
}

uint64_t ring_canary(uint32_t address) { return UINT64_C(0xBAD0000000000000) | (uint64_t(g_salt & 0xffff) << 32) | address; }
uint64_t arena_canary(uint32_t address) { return UINT64_C(0xC0FFEE0000000000) | (uint64_t(g_salt & 0xffff) << 24) | address; }

// fresh canaries in every ring word; `ring` mirrors what the footprint must hold afterwards
void poison_ring(Vbitgpt_engine_sim_top &dut, std::vector<uint64_t> &ring) {
    ++g_salt;
    ring.assign(kRingWords, 0);
    for (uint32_t i = 0; i < kRingWords; ++i) {
        ring[i] = ring_canary(kKringBase + i);
        dbg_write(dut, kSpaceFootprint, kKringBase + i, ring[i]);
    }
}
void ring_put(Vbitgpt_engine_sim_top &dut, std::vector<uint64_t> &ring, uint32_t address, uint64_t value) {
    if (address < kKringBase || address >= kRingEnd) fail("ring address out of range");
    ring[address - kKringBase] = value;
    dbg_write(dut, kSpaceFootprint, address, value);
}
void ring_expect(std::vector<uint64_t> &ring, uint32_t address, uint64_t value) {
    if (address < kKringBase || address >= kRingEnd) fail("ring address out of range");
    ring[address - kKringBase] = value;
}
void check_ring(Vbitgpt_engine_sim_top &dut, const std::vector<uint64_t> &ring) {
    for (uint32_t i = 0; i < kRingWords; ++i) {
        const uint64_t actual = dbg_read(dut, kSpaceFootprint, kKringBase + i);
        if (actual != ring[i]) fail("ring word " + std::to_string(kKringBase + i) + " expected=" + hex64(ring[i]) + " actual=" + hex64(actual));
    }
}
uint32_t kring_addr(uint32_t it, uint32_t slot, uint32_t d) { return kKringBase + it * kWindow * kD + slot * kD + d; }
uint32_t vring_addr(uint32_t it, uint32_t slot, uint32_t d) { return kVringBase + it * kWindow * kD + slot * kD + d; }
uint32_t kop_addr(uint32_t it, uint32_t d) { return kKopBase + it * kD + d; }
uint32_t vop_addr(uint32_t it, uint32_t d) { return kVopBase + it * kD + d; }

// the previous visible tokens j0..t-1 of iteration `it`, nprev of them in j order, into their ring slots
void preload_previous(Vbitgpt_engine_sim_top &dut, std::vector<uint64_t> &ring, uint32_t it, long t, size_t nprev,
                      const std::vector<uint64_t> &keys, const std::vector<uint64_t> &vals, size_t offset) {
    const long j0 = t - static_cast<long>(nprev);
    for (size_t j = 0; j < nprev; ++j) {
        const uint32_t slot = static_cast<uint32_t>((j0 + static_cast<long>(j)) % kWindow);
        for (uint32_t d = 0; d < kD; ++d) {
            ring_put(dut, ring, kring_addr(it, slot, d), keys[offset + j * kD + d]);
            ring_put(dut, ring, vring_addr(it, slot, d), vals[offset + j * kD + d]);
        }
    }
}

int ln_log2(int n) {
    if (n == 32) return 5;
    if (n == 128) return 7;
    fail("unsupported n=" + std::to_string(n));
}

const char *kLaneNames[8] = {"fp_mul", "wide_mul", "fp_div", "wide_div", "safe_exp", "inv_sqrt", "op6", "op7"};

void do_lane(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 9) fail("lane line needs 9 fields");
    const int op = std::stoi(f[2]);
    if (op < 0 || op > 7) fail("bad lane op");
    uint64_t a_hi, a_lo, b_hi, b_lo, e_hi, e_lo;
    parse_hex128(f[3], a_hi, a_lo);
    parse_hex128(f[4], b_hi, b_lo);
    parse_hex128(f[5], e_hi, e_lo);
    const bool full = f[6] == "full";
    if (!full && f[6] != "low") fail("bad check field");
    const bool div0 = f[7] == "1";
    const bool err = f[8] == "1";
    CmdResult r = run_cmd(dut, kCmdLane, static_cast<uint8_t>(op), a_lo, a_hi, b_lo, b_hi);
    expect_eq("lane low half", r.lo, e_lo);
    if (full) expect_eq("lane high half", r.hi, e_hi);
    const bool expect_fault = div0 || err;
    if (r.fault != expect_fault) fail("lane fault flag mismatch");
    if (expect_fault) {
        const uint8_t code = div0 ? kFaultDiv0 : kFaultLane;
        if (r.fault_code != code) fail("lane fault code expected=" + std::to_string(code) + " actual=" + std::to_string(r.fault_code));
    }
    g_spans[std::string("lane_") + kLaneNames[op]].add(r.cycles);
}

void do_round(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 4) fail("round line needs 4 fields");
    const uint64_t m = parse_hex64(f[2]);
    const int expected = std::stoi(f[3]);
    CmdResult r = run_cmd(dut, kCmdRound, 0, m, 0, 0, 0);
    expect_no_fault(r);
    const int actual = static_cast<int8_t>(r.lo & 0xff);
    if (actual != expected) fail("round expected=" + std::to_string(expected) + " actual=" + std::to_string(actual));
    if (r.lo != static_cast<uint64_t>(static_cast<int64_t>(actual))) fail("round result not sign-extended");
}

// ln <name> <n> <affine> <degenerate> x: g: b: out:
long g_degenerate = 0;
void do_ln(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 9) fail("ln line needs 9 fields");
    const int n = std::stoi(f[2]);
    const bool affine = f[3] == "1";
    const bool degenerate = f[4] == "1";
    const size_t count = static_cast<size_t>(n);
    auto x = parse_vec(f[5], "x", count, false);
    auto g = parse_vec(f[6], "g", count, true);
    auto b = parse_vec(f[7], "b", count, true);
    auto out = parse_vec(f[8], "out", count, false);
    if (affine != !g.empty() || affine != !b.empty()) fail("affine flag disagrees with g/b fields");
    // source in arena A at 0; plain output to arena N at 0, affine output to arena A at 256
    for (size_t i = 0; i < count; ++i) dbg_write(dut, kSpaceA, static_cast<uint32_t>(i), x[i]);
    const uint32_t gain_base = 0, bias_base = 128;
    if (affine) {
        for (size_t i = 0; i < count; ++i) dbg_write(dut, kSpaceFootprint, gain_base + static_cast<uint32_t>(i), g[i]);
        for (size_t i = 0; i < count; ++i) dbg_write(dut, kSpaceFootprint, bias_base + static_cast<uint32_t>(i), b[i]);
        g_image_loaded = false;
    }
    const uint32_t dst_base = affine ? 256 : 0;
    const uint64_t arg0 = static_cast<uint64_t>(ln_log2(n)) | (uint64_t(0) << 4) | (uint64_t(affine ? 0 : 1) << 13) |
                          (uint64_t(dst_base) << 14) | (uint64_t(affine ? 1 : 0) << 23) |
                          (uint64_t(gain_base) << 24) | (uint64_t(bias_base) << 38);
    CmdResult r = run_cmd(dut, kCmdLayerNorm, 0, arg0, 0, 0, 0);
    expect_no_fault(r);
    if (r.degenerate != degenerate) fail("LN_DEGENERATE flag mismatch");
    if (degenerate) ++g_degenerate;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t actual = dbg_read(dut, affine ? kSpaceA : kSpaceN, dst_base + static_cast<uint32_t>(i));
        if (actual != out[i]) fail("out[" + std::to_string(i) + "] expected=" + hex64(out[i]) + " actual=" + hex64(actual));
    }
    g_spans[std::string("ln") + std::to_string(n) + (affine ? "_affine" : "")].add(r.cycles);
}

// quant <name> <n> <beta> <fault> xn: amax: s: xq: scale:
void do_quant(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 10) fail("quant line needs 10 fields");
    const int n = std::stoi(f[2]);
    const uint64_t beta = parse_hex64(f[3]);
    const bool fault = f[4] == "1";
    const size_t count = static_cast<size_t>(n);
    auto xn = parse_vec(f[5], "xn", count, false);
    auto amax = parse_vec(f[6], "amax", 1, false);
    auto s = parse_vec(f[7], "s", 1, false);
    if (f[8].compare(0, 3, "xq:") != 0) fail("expected xq field");
    std::vector<int> xq;
    for (const std::string &item : split(f[8].substr(3), ',')) xq.push_back(std::stoi(item));
    if (xq.size() != count) fail("xq count mismatch");
    auto scale = parse_vec(f[9], "scale", 1, true);
    if (fault != scale.empty()) fail("fault flag disagrees with scale field");
    for (size_t i = 0; i < count; ++i) dbg_write(dut, kSpaceN, static_cast<uint32_t>(i), xn[i]);
    CmdResult r = run_cmd(dut, kCmdQuantize, 0, static_cast<uint64_t>(ln_log2(n)), beta, 0, 0);
    expect_eq("amax", r.aux, amax[0]);
    expect_eq("s", r.lo, s[0]);
    if (r.fault != fault) fail("quantizer fault flag mismatch code=" + std::to_string(r.fault_code));
    if (fault) {
        if (r.fault_code != kFaultDiv0) fail("quantizer fault code expected=2 actual=" + std::to_string(r.fault_code));
        if (s[0] != 0) fail("producer marked a fault with a nonzero s");
        ++g_faults;
    } else {
        expect_eq("scale", r.hi, scale[0]);
    }
    for (size_t i = 0; i < count; ++i) {
        const int actual = static_cast<int8_t>(dbg_read(dut, kSpaceQ, static_cast<uint32_t>(i)) & 0xff);
        if (actual != xq[i]) fail("xq[" + std::to_string(i) + "] expected=" + std::to_string(xq[i]) + " actual=" + std::to_string(actual));
    }
    g_spans[std::string("quant") + std::to_string(n)].add(r.cycles);
}

int mv_log2(int in) {
    switch (in) {
        case 32: return 5;
        case 64: return 6;
        case 128: return 7;
        default: fail("matvec width must be 32, 64 or 128"); return 0;
    }
}

// matvec <name> <in> <outn> <bias_en> <relu> <residual> <dst_is_s> <dst_base> <scale> <fault> <rows_ok>
//        w:<words|-> xq:<ints> bias:<hex|-> x:<hex|-> acc:<int|-> y:<hex|->
// The destination rows are filled with a canary first, so a row the engine
// must not write (after an invalid code, or on a shape fault) is checked too.
void do_matvec(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 18) fail("matvec line needs 18 fields");
    const int in = std::stoi(f[2]);
    const int outn = std::stoi(f[3]);
    const bool bias_en = f[4] == "1", relu = f[5] == "1", residual = f[6] == "1", dst_is_s = f[7] == "1";
    const uint32_t dst_base = static_cast<uint32_t>(std::stoul(f[8]));
    const uint64_t scale = parse_hex64(f[9]);
    const int fault = std::stoi(f[10]);
    const size_t rows_ok = std::stoul(f[11]);
    if (outn < 0 || outn > 255 || rows_ok > static_cast<size_t>(outn)) fail("bad matvec shape");
    if (fault != 0 && fault != kFaultShape && fault != kFaultTernary) fail("bad matvec fault code in vector");
    if (fault == 0 && rows_ok != static_cast<size_t>(outn)) fail("rows_ok disagrees with the fault");
    if (fault == kFaultShape && rows_ok != 0) fail("a shape fault writes no row");
    const size_t words_n = static_cast<size_t>(outn) * static_cast<size_t>(in / 32);
    auto words = parse_vec(f[12], "w", words_n, true);
    if (words.size() != words_n) fail("w count mismatch");
    if (f[13].compare(0, 3, "xq:") != 0) fail("expected xq field");
    std::vector<int> xq;
    for (const std::string &item : split(f[13].substr(3), ',')) xq.push_back(std::stoi(item));
    if (xq.size() != static_cast<size_t>(in)) fail("xq count mismatch");
    auto bias = parse_vec(f[14], "bias", static_cast<size_t>(outn), true);
    if (bias_en != !bias.empty() && outn > 0) fail("bias field disagrees with bias_en");
    auto x = parse_vec(f[15], "x", static_cast<size_t>(outn), true);
    const bool x_expected = residual && !dst_is_s;
    if (x_expected != !x.empty() && outn > 0) fail("x field disagrees with residual/dst_is_s");
    if (f[16].compare(0, 4, "acc:") != 0) fail("expected acc field");
    const std::string acc_text = f[16].substr(4);
    auto y = parse_vec(f[17], "y", rows_ok, true);
    if (y.size() != rows_ok) fail("y count mismatch");

    const uint8_t dst_space = dst_is_s ? kSpaceS : kSpaceA;
    const uint32_t dst_words = dst_is_s ? kArenaSWords : kArenaAWords;
    for (size_t i = 0; i < xq.size(); ++i) dbg_write(dut, kSpaceQ, static_cast<uint32_t>(i), static_cast<uint64_t>(xq[i] & 0xff));
    for (size_t k = 0; k < words_n; ++k) dbg_write(dut, kSpaceFootprint, kMatvecWBase + static_cast<uint32_t>(k), words[k]);
    if (bias_en) for (int o = 0; o < outn; ++o) dbg_write(dut, kSpaceFootprint, kMatvecBiasBase + static_cast<uint32_t>(o), bias[o]);
    g_image_loaded = false;
    for (int o = 0; o < outn; ++o) {
        const uint32_t address = dst_base + static_cast<uint32_t>(o);
        if (address >= dst_words) continue;   // a shape-fault vector may name rows outside the arena
        dbg_write(dut, dst_space, address, x_expected ? x[o] : (UINT64_C(0xC0FFEE0000000000) | address));
    }
    const uint64_t arg0 = static_cast<uint64_t>(mv_log2(in))
        | (static_cast<uint64_t>(outn) << 4)
        | (static_cast<uint64_t>(bias_en) << 12)
        | (static_cast<uint64_t>(relu) << 13)
        | (static_cast<uint64_t>(residual) << 14)
        | (static_cast<uint64_t>(dst_is_s) << 15)
        | (static_cast<uint64_t>(dst_base) << 16)
        | (static_cast<uint64_t>(kMatvecWBase) << 25)
        | (static_cast<uint64_t>(kMatvecBiasBase) << 39);
    CmdResult r = run_cmd(dut, kCmdMatvec, 0, arg0, scale, 0, 0);
    if (fault == 0) {
        expect_no_fault(r);
    } else {
        if (!r.fault) fail("matvec fault expected=" + std::to_string(fault) + " but the engine reported none");
        if (r.fault_code != fault) fail("matvec fault code expected=" + std::to_string(fault) + " actual=" + std::to_string(r.fault_code));
        ++g_faults;
    }
    expect_eq("rows_done", r.hi, static_cast<uint64_t>(rows_ok));
    if (acc_text != "-") expect_eq("acc", r.aux, static_cast<uint64_t>(static_cast<int64_t>(std::stol(acc_text))));
    if (rows_ok > 0) expect_eq("last y", r.lo, y[rows_ok - 1]);
    for (int o = 0; o < outn; ++o) {
        const uint32_t address = dst_base + static_cast<uint32_t>(o);
        if (address >= dst_words) continue;
        const uint64_t actual = dbg_read(dut, dst_space, address);
        const uint64_t expected = static_cast<size_t>(o) < rows_ok ? y[o]
            : (x_expected ? x[o] : (UINT64_C(0xC0FFEE0000000000) | address));
        const std::string what = (static_cast<size_t>(o) < rows_ok ? "y[" : "unwritten row [") + std::to_string(o) + "]";
        expect_eq(what.c_str(), actual, expected);
    }
    g_spans[fault ? std::string("matvec_fault")
                  : std::string("matvec") + std::to_string(in) + "x" + std::to_string(outn)].add(r.cycles);
}

}  // namespace

// attn <name> <it> <t> <fault> <nk> q:32 k:32 v:32 kop:32|- vop:32|- keys:nprev*32|- vals:nprev*32|- att:32|-
// One ATTENTION command on a poisoned ring: only slot t mod 6 of iteration it (and kop/vop when t = 0) may change.
void do_attn(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 14) fail("attn field count");
    const long it = std::stol(f[2]), t = std::stol(f[3]);
    const int fault = std::stoi(f[4]);
    const long nk = std::stol(f[5]);
    const size_t nprev = static_cast<size_t>(t < static_cast<long>(kWindow) - 1 ? t : static_cast<long>(kWindow) - 1);
    const bool use_op = t >= static_cast<long>(kWindow);
    auto q = parse_vec(f[6], "q", kD, false);
    auto k = parse_vec(f[7], "k", kD, false);
    auto v = parse_vec(f[8], "v", kD, false);
    auto kop = parse_vec(f[9], "kop", kD, true);
    auto vop = parse_vec(f[10], "vop", kD, true);
    auto keys = parse_vec(f[11], "keys", nprev * kD, true);
    auto vals = parse_vec(f[12], "vals", nprev * kD, true);
    auto att = parse_vec(f[13], "att", kD, true);
    if (use_op != !kop.empty() || use_op != !vop.empty()) fail("kop/vop presence disagrees with t");
    if ((nprev > 0) != !keys.empty() || (nprev > 0) != !vals.empty()) fail("keys/vals presence disagrees with t");
    if (fault != att.empty()) fail("att presence disagrees with fault");
    if (!fault && nk != static_cast<long>(nprev) + 1 + (use_op ? 1 : 0)) fail("nk disagrees with t");
    if (t < 0 || t > 255 || it < 0 || it > 3) fail("attn operands out of range");

    std::vector<uint64_t> ring;
    poison_ring(dut, ring);
    for (uint32_t d = 0; d < kD; ++d) {
        dbg_write(dut, kSpaceA, kQBase + d, q[d]);
        dbg_write(dut, kSpaceA, kKBase + d, k[d]);
        dbg_write(dut, kSpaceA, kVBase + d, v[d]);
        dbg_write(dut, kSpaceA, kAttBase + d, arena_canary(kAttBase + d));
    }
    if (it < 3) {
        if (use_op) for (uint32_t d = 0; d < kD; ++d) {
            ring_put(dut, ring, kop_addr(static_cast<uint32_t>(it), d), kop[d]);
            ring_put(dut, ring, vop_addr(static_cast<uint32_t>(it), d), vop[d]);
        }
        preload_previous(dut, ring, static_cast<uint32_t>(it), t, nprev, keys, vals, 0);
    }
    const uint64_t arg0 = static_cast<uint64_t>(it) | (static_cast<uint64_t>(t) << 8);
    CmdResult r = run_cmd(dut, kCmdAttention, 0, arg0, 0, 0, 0);
    if (fault) {
        if (!r.fault || r.fault_code != kFaultShape) fail("expected shape fault code=" + std::to_string(r.fault_code));
        ++g_faults;
        for (uint32_t d = 0; d < kD; ++d) expect_eq("att canary", dbg_read(dut, kSpaceA, kAttBase + d), arena_canary(kAttBase + d));
        check_ring(dut, ring);
        g_spans["attn_fault"].add(r.cycles);
        return;
    }
    expect_no_fault(r);
    expect_eq("nk", r.hi, static_cast<uint64_t>(nk));
    for (uint32_t d = 0; d < kD; ++d) {
        const uint64_t actual = dbg_read(dut, kSpaceA, kAttBase + d);
        if (actual != att[d]) fail("att[" + std::to_string(d) + "] expected=" + hex64(att[d]) + " actual=" + hex64(actual));
    }
    expect_eq("result_lo", r.lo, att[kD - 1]);
    const uint32_t slot = static_cast<uint32_t>(t % kWindow), iu = static_cast<uint32_t>(it);
    for (uint32_t d = 0; d < kD; ++d) {
        ring_expect(ring, kring_addr(iu, slot, d), k[d]);
        ring_expect(ring, vring_addr(iu, slot, d), v[d]);
        if (t == 0) { ring_expect(ring, kop_addr(iu, d), k[d]); ring_expect(ring, vop_addr(iu, d), v[d]); }
    }
    check_ring(dut, ring);
    g_spans[std::string("attn_nk") + std::to_string(nk)].add(r.cycles);
}

// token <name> <tok> <sig> <seg> <t> <fault> <degenerate> <chk> logits:17|- x:32|- k:96|- v:96|- kop:96|- vop:96|- keys:3*nprev*32|- vals:3*nprev*32|-
// One TOKEN command on the model image and a poisoned ring holding the pre-state; the head is compared after the token.
void do_token(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 17) fail("token field count");
    const long tok = std::stol(f[2]), sig = std::stol(f[3]), seg = std::stol(f[4]), t = std::stol(f[5]);
    const int fault = std::stoi(f[6]), degenerate = std::stoi(f[7]);
    const uint64_t chk = parse_hex64(f[8]);
    const size_t nprev = static_cast<size_t>(t < static_cast<long>(kWindow) - 1 ? t : static_cast<long>(kWindow) - 1);
    const bool use_op = t >= static_cast<long>(kWindow);
    auto logits = parse_vec(f[9], "logits", kVocab, true);
    auto x = parse_vec(f[10], "x", kD, true);
    auto k = parse_vec(f[11], "k", kLoop * kD, true);
    auto v = parse_vec(f[12], "v", kLoop * kD, true);
    auto kop = parse_vec(f[13], "kop", kLoop * kD, true);
    auto vop = parse_vec(f[14], "vop", kLoop * kD, true);
    auto keys = parse_vec(f[15], "keys", kLoop * nprev * kD, true);
    auto vals = parse_vec(f[16], "vals", kLoop * nprev * kD, true);
    if (tok < 0 || tok > 31 || sig < 0 || sig > 7 || seg < 0 || seg > 7 || t < 0 || t > 255) fail("token operands out of range");
    if (fault != logits.empty() || fault != x.empty() || fault != k.empty() || fault != v.empty()) fail("result presence disagrees with fault");
    if (!fault && (use_op != !kop.empty() || use_op != !vop.empty())) fail("kop/vop presence disagrees with t");
    if (!fault && ((nprev > 0) != !keys.empty() || (nprev > 0) != !vals.empty())) fail("keys/vals presence disagrees with t");

    ensure_image(dut);
    std::vector<uint64_t> ring;
    poison_ring(dut, ring);
    if (!fault) for (uint32_t it = 0; it < kLoop; ++it) {
        if (use_op) for (uint32_t d = 0; d < kD; ++d) {
            ring_put(dut, ring, kop_addr(it, d), kop[it * kD + d]);
            ring_put(dut, ring, vop_addr(it, d), vop[it * kD + d]);
        }
        preload_previous(dut, ring, it, t, nprev, keys, vals, it * nprev * kD);
    }
    for (uint32_t i = 0; i < kVocab; ++i) dbg_write(dut, kSpaceS, kLogitsBase + i, arena_canary(kLogitsBase + i));
    const uint64_t arg0 = static_cast<uint64_t>(tok) | (static_cast<uint64_t>(sig) << 8) | (static_cast<uint64_t>(seg) << 16) |
                          (static_cast<uint64_t>(t) << 24);
    CmdResult r = run_cmd(dut, kCmdToken, 0, arg0, 0, 0, 0, kTokenCycles);
    if (fault) {
        if (!r.fault || r.fault_code != kFaultShape) fail("expected shape fault code=" + std::to_string(r.fault_code));
        ++g_faults;
        expect_eq("tokens completed", r.hi, 0);
        for (uint32_t i = 0; i < kVocab; ++i) expect_eq("logit canary", dbg_read(dut, kSpaceS, kLogitsBase + i), arena_canary(kLogitsBase + i));
        check_ring(dut, ring);
        g_spans["token_fault"].add(r.cycles);
        return;
    }
    expect_no_fault(r);
    if (r.degenerate != (degenerate != 0)) fail("degenerate flag disagrees");
    if (degenerate) ++g_degenerate;
    for (uint32_t i = 0; i < kVocab; ++i) {
        const uint64_t actual = dbg_read(dut, kSpaceS, kLogitsBase + i);
        if (actual != logits[i]) fail("logits[" + std::to_string(i) + "] expected=" + hex64(logits[i]) + " actual=" + hex64(actual));
    }
    expect_eq("result_lo (logit 1)", r.lo, logits[1]);
    expect_eq("result_hi (logit 2)", r.hi, logits[2]);
    expect_eq("aux (chk)", r.aux, chk);
    for (uint32_t d = 0; d < kD; ++d) {
        const uint64_t actual = dbg_read(dut, kSpaceA, d);
        if (actual != x[d]) fail("x[" + std::to_string(d) + "] expected=" + hex64(x[d]) + " actual=" + hex64(actual));
    }
    const uint32_t slot = static_cast<uint32_t>(t % kWindow);
    for (uint32_t it = 0; it < kLoop; ++it) for (uint32_t d = 0; d < kD; ++d) {
        ring_expect(ring, kring_addr(it, slot, d), k[it * kD + d]);
        ring_expect(ring, vring_addr(it, slot, d), v[it * kD + d]);
        if (t == 0) { ring_expect(ring, kop_addr(it, d), k[it * kD + d]); ring_expect(ring, vop_addr(it, d), v[it * kD + d]); }
    }
    check_ring(dut, ring);
    g_spans["token"].add(r.cycles);
}

// run <name> <op_tok> <a> <b> <n> <fault> <r> <tokens> <chk> <degenerate> <poison|keep>
// One RUN command: a whole run_op stream on the model image; the rings are poisoned first or kept from the previous vector.
void do_run(Vbitgpt_engine_sim_top &dut, const std::vector<std::string> &f) {
    if (f.size() != 12) fail("run field count");
    const long op_tok = std::stol(f[2]);
    const uint64_t a = parse_hex64(f[3]), b = parse_hex64(f[4]);
    const long n = std::stol(f[5]);
    const int fault = std::stoi(f[6]);
    const uint64_t r_expect = parse_hex64(f[7]);
    const long tokens = std::stol(f[8]);
    const uint64_t chk = parse_hex64(f[9]);
    const int degenerate = std::stoi(f[10]);
    if (f[11] != "poison" && f[11] != "keep") fail("ring directive");
    if (op_tok < 0 || op_tok > 31 || n < 0 || n > 127) fail("run operands out of range");
    ensure_image(dut);
    std::vector<uint64_t> ring;
    if (f[11] == "poison") poison_ring(dut, ring);
    const uint64_t arg2 = static_cast<uint64_t>(op_tok) | (static_cast<uint64_t>(n) << 8);
    const uint64_t limit = kTokenCycles * static_cast<uint64_t>(3 * (n > 0 ? n : 1) + 1);
    CmdResult r = run_cmd(dut, kCmdRun, 0, a, b, arg2, 0, limit);
    if (fault) {
        if (!r.fault || r.fault_code != kFaultShape) fail("expected shape fault code=" + std::to_string(r.fault_code));
        ++g_faults;
        expect_eq("result_lo", r.lo, 0);
        expect_eq("tokens completed", r.hi, 0);
        expect_eq("aux", r.aux, 0);
        if (f[11] == "poison") check_ring(dut, ring);
        g_spans["run_fault"].add(r.cycles);
        return;
    }
    expect_no_fault(r);
    expect_eq("r", r.lo, r_expect);
    expect_eq("tokens", r.hi, static_cast<uint64_t>(tokens));
    expect_eq("chk", r.aux, chk);
    if (r.degenerate != (degenerate != 0)) fail("degenerate flag disagrees");
    if (degenerate) ++g_degenerate;
    g_spans[std::string("run_n") + std::to_string(n)].add(r.cycles);
}

void load_image(const char *path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) fail("cannot open model image");
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.size() != kImageBytes) fail("model image size " + std::to_string(bytes.size()) + " expected " + std::to_string(kImageBytes));
    g_image.assign(kPayloadWords, 0);
    for (size_t w = 0; w < kPayloadWords; ++w) {
        uint64_t value = 0;
        for (size_t i = 0; i < 8; ++i) value |= static_cast<uint64_t>(bytes[kImageHeaderBytes + 8 * w + i]) << (8 * i);
        g_image[w] = value;
    }
}

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    if (argc != 3) {
        std::fprintf(stderr, "usage: Vbitgpt_engine_sim_top <engine_vectors.txt> <model_image.bin>\n");
        return 2;
    }
    std::ifstream in(argv[1]);
    if (!in) fail("cannot open vector file");
    load_image(argv[2]);
    std::string header;
    if (!std::getline(in, header)) fail("empty vector file");
    auto hf = split(header, ' ');
    if (hf.size() < 2 || hf[0].size() != 10 || hf[0][0] != 'F' || hf[0][1] < '0' || hf[0][1] > '9' ||
        hf[0].compare(2, 8, "_VECTORS") != 0 || hf[1].compare(0, 6, "count=") != 0) fail("bad header line");
    g_tag = hf[0].substr(0, 2);
    const long count = std::stol(hf[1].substr(6));
    long tokens = -1;
    bool scale_seen = false;
    for (const std::string &item : hf) {
        if (item.compare(0, 7, "tokens=") == 0) tokens = std::stol(item.substr(7));
        if (item.compare(0, 11, "attn_scale=") == 0) {
            scale_seen = true;
            if (parse_hex64(item.substr(11)) != kAttnScale) fail("header attn_scale disagrees with the attention unit's constant");
        }
    }
    if (count <= 0 || tokens <= 0 || !scale_seen) fail("bad header counts");

    Vbitgpt_engine_sim_top dut;
    dut.clk = 0;
    dut.rst_n = 0;
    dut.cmd_valid = 0;
    dut.dbg_valid = 0;
    for (int i = 0; i < 4; ++i) tick(dut);
    dut.rst_n = 1;
    for (int i = 0; i < 4; ++i) tick(dut);

    long seen = 0, lanes = 0, rounds = 0, lns = 0, quants = 0, matvecs = 0, attns = 0, toks = 0, runs = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) fail("blank line after " + std::to_string(seen) + " vectors");
        auto f = split(line, ' ');
        if (f.size() < 3) fail("malformed line: " + line);
        g_current = f[1];
        if (f[0] == "lane") { do_lane(dut, f); ++lanes; }
        else if (f[0] == "round") { do_round(dut, f); ++rounds; }
        else if (f[0] == "ln") { do_ln(dut, f); ++lns; }
        else if (f[0] == "quant") { do_quant(dut, f); ++quants; }
        else if (f[0] == "matvec") { do_matvec(dut, f); ++matvecs; }
        else if (f[0] == "attn") { do_attn(dut, f); ++attns; }
        else if (f[0] == "token") { do_token(dut, f); ++toks; }
        else if (f[0] == "run") { do_run(dut, f); ++runs; }
        else fail("unknown vector kind " + f[0]);
        ++seen;
        if (seen > count) fail("more vectors than the header count");
        if (dut.mem_fault) fail("footprint memory fault");
    }
    if (seen != count) fail("header count=" + std::to_string(count) + " but " + std::to_string(seen) + " vectors read");
    if (lanes == 0 || rounds == 0 || lns == 0 || quants == 0 || matvecs == 0) fail("a vector kind is missing");
    if (g_tag >= "F5" && (attns == 0 || toks == 0 || runs == 0)) fail("an F5 vector kind is missing");
    if (g_faults == 0 || g_degenerate == 0) fail("no fault or no degenerate vector exercised");

    std::string spans;
    for (const auto &kv : g_spans) {
        char text[128];
        std::snprintf(text, sizeof text, " %s=%" PRIu64 "-%" PRIu64, kv.first.c_str(), kv.second.min, kv.second.max);
        spans += text;
    }
    std::printf("%s_PARITY=PASS vectors=%ld lane=%ld round=%ld ln=%ld quant=%ld matvec=%ld attn=%ld token=%ld run=%ld faults=%ld degenerate=%ld trace_tokens=%ld sim_cycles=%" PRIu64 "%s\n",
                g_tag.c_str(), seen, lanes, rounds, lns, quants, matvecs, attns, toks, runs, g_faults, g_degenerate, tokens, g_cycles, spans.c_str());
    return 0;
}
