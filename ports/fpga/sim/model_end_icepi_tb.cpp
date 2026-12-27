// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Verilator testbench for bitgpt_model_end_icepi_top: plays the host.  It
// sends MODEL_BEGIN-shaped headers over usb_rx (length, digest), decodes the
// reply line on usb_tx and requires the digest, verdict and flag PROTOCOL.md
// predicts for each: the pinned declaration passes; a wrong digest fails check
// 4; a declared length above the ROM's fails check 1 and one below it check 2;
// a header left half sent is discarded by the idle timeout; runs follow each
// other back to back.  With a fault hex in the ROM (offset and xor given), the
// pinned declaration fails check 4 (or 3 when the fingerprint is hit) and the
// recomputed one fails check 5.  Build with -GHEARTBEAT_BIT and -GIDLE_LOG2
// small enough to simulate.
//
//   model_end_icepi_tb <model_image.bin> [clks_per_bit] [fault_offset fault_xor]
#include "Vbitgpt_model_end_icepi_top.h"
#include "verilated.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

static const uint32_t KREF[64] = {
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static inline uint32_t rotr(uint32_t x, int n){ return (x>>n)|(x<<(32-n)); }
static std::vector<uint8_t> sha256_ref(const std::vector<uint8_t>& msg) {
    uint32_t H[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    std::vector<uint8_t> m = msg; uint64_t bitlen=(uint64_t)msg.size()*8; m.push_back(0x80);
    while (m.size()%64!=56) m.push_back(0);
    for (int i=7;i>=0;--i) m.push_back((uint8_t)(bitlen>>(8*i)));
    for (size_t off=0; off<m.size(); off+=64) {
        uint32_t W[64];
        for (int i=0;i<16;++i) W[i]=(uint32_t)m[off+4*i]<<24|(uint32_t)m[off+4*i+1]<<16|(uint32_t)m[off+4*i+2]<<8|m[off+4*i+3];
        for (int i=16;i<64;++i){ uint32_t s0=rotr(W[i-15],7)^rotr(W[i-15],18)^(W[i-15]>>3); uint32_t s1=rotr(W[i-2],17)^rotr(W[i-2],19)^(W[i-2]>>10); W[i]=W[i-16]+s0+W[i-7]+s1; }
        uint32_t a=H[0],b=H[1],c=H[2],d=H[3],e=H[4],f=H[5],g=H[6],h=H[7];
        for (int i=0;i<64;++i){ uint32_t S1=rotr(e,6)^rotr(e,11)^rotr(e,25); uint32_t ch=(e&f)^(~e&g); uint32_t t1=h+S1+ch+KREF[i]+W[i]; uint32_t S0=rotr(a,2)^rotr(a,13)^rotr(a,22); uint32_t maj=(a&b)^(a&c)^(b&c); uint32_t t2=S0+maj; h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2; }
        H[0]+=a;H[1]+=b;H[2]+=c;H[3]+=d;H[4]+=e;H[5]+=f;H[6]+=g;H[7]+=h;
    }
    std::vector<uint8_t> out(32);
    for (int i=0;i<8;++i) for (int j=0;j<4;++j) out[4*i+j]=(uint8_t)(H[i]>>(24-8*j));
    return out;
}
static std::string hex(const std::vector<uint8_t>& d){ std::string s; char b[3]; for (auto x: d){ snprintf(b,3,"%02x",x); s+=b; } return s; }

static Vbitgpt_model_end_icepi_top* dut;
static uint64_t cycles = 0, cpb = 434;
static int framing = 0, led0_toggles = 0, led0_prev = -1;
static int ustate = 0, nbit = 0; static uint64_t bit0 = 0; static uint8_t ch = 0;
static std::string line; static std::vector<std::string> lines;

static void tick() {
    dut->clk = 1; dut->eval(); dut->clk = 0; dut->eval(); cycles++;
    const int tx = dut->usb_tx, led0 = dut->led & 1;
    if (led0_prev >= 0 && led0 != led0_prev) led0_toggles++;
    led0_prev = led0;
    switch (ustate) {
    case 0: if (!tx) { ustate = 1; bit0 = cycles; nbit = 0; ch = 0; } break;
    case 1: {
        const uint64_t t = cycles - bit0;
        if (t == cpb / 2) { if (tx) ustate = 0; }
        else if (nbit < 8 && t == cpb / 2 + cpb * (uint64_t)(nbit + 1)) { ch |= (uint8_t)(tx << nbit); nbit++; }
        else if (t == cpb / 2 + cpb * 9) {
            if (!tx) framing++;
            if (ch == '\n') { while (!line.empty() && line.back() == '\r') line.pop_back(); lines.push_back(line); line.clear(); }
            else line.push_back((char)ch);
            ustate = 2;
        }
        break; }
    default: if (tx) ustate = 0; break;
    }
}
static void send_byte(uint8_t b) {   // 8N1 on usb_rx at cpb cycles per bit
    dut->usb_rx = 0; for (uint64_t i = 0; i < cpb; ++i) tick();
    for (int k = 0; k < 8; ++k) { dut->usb_rx = (b >> k) & 1; for (uint64_t i = 0; i < cpb; ++i) tick(); }
    dut->usb_rx = 1; for (uint64_t i = 0; i < cpb; ++i) tick();
}
static void send_header(uint32_t declared, const std::vector<uint8_t>& digest, size_t nbytes = 36) {
    std::vector<uint8_t> hdr = {(uint8_t)(declared>>24),(uint8_t)(declared>>16),(uint8_t)(declared>>8),(uint8_t)declared};
    hdr.insert(hdr.end(), digest.begin(), digest.end());
    for (size_t i = 0; i < nbytes && i < hdr.size(); ++i) send_byte(hdr[i]);
}
static bool wait_line(std::string& out, uint64_t limit) {
    const size_t had = lines.size();
    for (uint64_t i = 0; i < limit && lines.size() == had; ++i) tick();
    if (lines.size() == had) return false;
    out = lines.back(); return true;
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 2) { fprintf(stderr, "usage: model_end_icepi_tb <image.bin> [clks_per_bit] [fault_offset fault_xor]\n"); return 2; }
    cpb = argc > 2 ? strtoull(argv[2], nullptr, 10) : 434;
    const bool faulted = argc > 4;
    const size_t fault_off = faulted ? strtoull(argv[3], nullptr, 0) : 0;
    const uint8_t fault_xor = faulted ? (uint8_t)strtoul(argv[4], nullptr, 0) : 0;

    std::ifstream f(argv[1], std::ios::binary);
    std::vector<uint8_t> img((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const std::vector<uint8_t> pinned = sha256_ref(img);
    const std::string PINNED = "a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b";
    int fails = 0;
    if (img.size() != 27312 || hex(pinned) != PINNED) { printf("MODEL IMAGE IS NOT THE PINNED IMAGE\n"); fails++; }
    const uint32_t N = (uint32_t)img.size();
    std::vector<uint8_t> rom = img;                 // what the ROM holds
    if (faulted) rom[fault_off] ^= fault_xor;
    const std::vector<uint8_t> rom_digest = sha256_ref(rom);
    const bool fp_hit = faulted && fault_off >= 96 && fault_off <= 103;
    std::vector<uint8_t> garbage(32, 0x5a);

    dut = new Vbitgpt_model_end_icepi_top;
    dut->clk = 0; dut->usb_rx = 1; dut->eval();
    for (int i = 0; i < 2000; ++i) tick();         // configuration-init reset

    // ROM stream ~427 blocks x 2,425 cycles, then the line: 70 chars x 10 bits.
    const uint64_t LIMIT = 1200000ULL + 2ULL * 70 * 10 * cpb + 200000ULL;
    struct Case { std::string name; uint32_t declared; std::vector<uint8_t> host; std::string expect; };
    std::vector<Case> cases;
    if (!faulted) {
        cases.push_back({"pass",              N,   pinned,  PINNED + " P 0"});
        cases.push_back({"wrong-digest",      N,   garbage, PINNED + " F 1"});
        cases.push_back({"declared-above",    N+1, pinned,  PINNED + " F 8"});
        cases.push_back({"declared-below",    N-1, sha256_ref(std::vector<uint8_t>(img.begin(), img.end()-1)), hex(sha256_ref(std::vector<uint8_t>(img.begin(), img.end()-1))) + " F 4"});
        cases.push_back({"declared-zero",     0,   garbage, hex(sha256_ref({})) + " F 4"});
        cases.push_back({"pass-again",        N,   pinned,  PINNED + " P 0"});
    } else {
        cases.push_back({"fault-host-pinned",     N, pinned,     hex(rom_digest) + (fp_hit ? " F 2" : " F 1")});
        cases.push_back({"fault-host-recomputed", N, rom_digest, hex(rom_digest) + (fp_hit ? " F 2" : " F 4")});
    }
    for (auto& c : cases) {
        const uint64_t t0 = cycles;
        send_header(c.declared, c.host);
        std::string got;
        const bool ok = wait_line(got, LIMIT) && got == c.expect;
        if (!ok) fails++;
        printf("%-24s %s got=\"%s\" expect=\"%s\" cycles=%llu led=%x\n", c.name.c_str(), ok ? "PASS" : "FAIL",
               got.c_str(), c.expect.c_str(), (unsigned long long)(cycles - t0), dut->led & 0x1f);
        if (ok && c.expect.find(" P ") != std::string::npos && (((dut->led >> 2) & 1) != 1 || ((dut->led >> 3) & 1) != 0)) { fails++; printf("  LED verdict bits wrong after a pass\n"); }
        if (ok && c.expect.find(" F ") != std::string::npos && (((dut->led >> 2) & 1) != 0 || ((dut->led >> 3) & 1) != 1)) { fails++; printf("  LED verdict bits wrong after a fail\n"); }
    }
    if (!faulted) {
        // Half a header, silence past the idle timeout, then a clean run.
        const size_t had = lines.size();
        send_header(N, pinned, 20);
        for (uint64_t i = 0; i < (1ULL << 17) + 4 * cpb; ++i) tick();
        const bool quiet = lines.size() == had;
        send_header(N, pinned);
        std::string got;
        const bool ok = quiet && wait_line(got, LIMIT) && got == PINNED + " P 0";
        if (!ok) fails++;
        printf("%-24s %s quiet=%d got=\"%s\"\n", "half-header-timeout", ok ? "PASS" : "FAIL", (int)quiet, got.c_str());
    }
    for (int i = 0; i < 20000; ++i) tick();
    const bool pass = fails == 0 && framing == 0 && led0_toggles >= 2;
    printf("MODEL_END_ICEPI_TB=%s cases=%zu fails=%d framing_errors=%d heartbeat_toggles=%d lines=%zu clks_per_bit=%llu cycles=%llu%s\n",
           pass ? "PASS" : "FAIL", cases.size() + (faulted ? 0 : 1), fails, framing, led0_toggles, lines.size(),
           (unsigned long long)cpb, (unsigned long long)cycles, faulted ? " rom=faulted" : " rom=pristine");
    delete dut;
    return pass ? 0 : 1;
}
