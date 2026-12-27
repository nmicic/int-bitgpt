// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Verilator testbench for bitgpt_sha256_serial: FIPS 180-4 vectors, random
// messages against a reference implementation, the pinned model image, and
// back-to-back / gapped byte delivery.  Every run also parks a random 32-byte
// host digest through the host byte port, either before the message or offered
// alongside it (write-port arbitration), and requires the eight host_word
// values to come back with the digest words and host_ready to drop after the
// 32nd byte.  Also asserts that the single EBR never reads and writes the same
// address in one cycle (silicon returns undefined data there; the inferred
// model would hide it).
#include "Vbitgpt_sha256_serial.h"
#include "Vbitgpt_sha256_serial___024root.h"
#include "verilated.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <random>

// ---- reference SHA-256 -------------------------------------------------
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
static void sha256_ref(const std::vector<uint8_t>& msg, uint32_t out[8]) {
    uint32_t H[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    std::vector<uint8_t> m = msg;
    uint64_t bitlen = (uint64_t)msg.size()*8;
    m.push_back(0x80);
    while (m.size()%64 != 56) m.push_back(0);
    for (int i=7;i>=0;--i) m.push_back((uint8_t)(bitlen>>(8*i)));
    for (size_t off=0; off<m.size(); off+=64) {
        uint32_t W[64];
        for (int i=0;i<16;++i) W[i]=(uint32_t)m[off+4*i]<<24|(uint32_t)m[off+4*i+1]<<16|(uint32_t)m[off+4*i+2]<<8|m[off+4*i+3];
        for (int i=16;i<64;++i){ uint32_t s0=rotr(W[i-15],7)^rotr(W[i-15],18)^(W[i-15]>>3); uint32_t s1=rotr(W[i-2],17)^rotr(W[i-2],19)^(W[i-2]>>10); W[i]=W[i-16]+s0+W[i-7]+s1; }
        uint32_t a=H[0],b=H[1],c=H[2],d=H[3],e=H[4],f=H[5],g=H[6],h=H[7];
        for (int i=0;i<64;++i){ uint32_t S1=rotr(e,6)^rotr(e,11)^rotr(e,25); uint32_t ch=(e&f)^(~e&g); uint32_t t1=h+S1+ch+KREF[i]+W[i]; uint32_t S0=rotr(a,2)^rotr(a,13)^rotr(a,22); uint32_t maj=(a&b)^(a&c)^(b&c); uint32_t t2=S0+maj; h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2; }
        H[0]+=a;H[1]+=b;H[2]+=c;H[3]+=d;H[4]+=e;H[5]+=f;H[6]+=g;H[7]+=h;
    }
    for (int i=0;i<8;++i) out[i]=H[i];
}
static std::string hex(const uint32_t d[8]){ char b[80]; for(int i=0;i<8;++i) snprintf(b+8*i,9,"%08x",d[i]); return std::string(b,64); }

// ---- DUT driver ----------------------------------------------------------
static Vbitgpt_sha256_serial* dut;
static uint64_t cycles=0, collisions=0;
static void tick() {
    dut->clk=0; dut->eval();
    // Same-cycle same-address read/write check on the EBR.
    if (dut->rootp->bitgpt_sha256_serial__DOT__rd_en && dut->rootp->bitgpt_sha256_serial__DOT__wr_en &&
        dut->rootp->bitgpt_sha256_serial__DOT__rd_addr == dut->rootp->bitgpt_sha256_serial__DOT__wr_addr) collisions++;
    dut->clk=1; dut->eval(); cycles++;
}
struct Result { uint32_t d[8]; uint32_t h[8]; uint64_t cyc_total, cyc_final; int words; bool ok; bool host_ok; };

// gap_mode: 0 = a byte every cycle when ready; 1 = random gaps; 2 = fixed gap
// host_mode: 0 = the 32 host bytes before the message; 1 = offered alongside it
static Result run_hash(const std::vector<uint8_t>& msg, const uint8_t host[32], int gap_mode, int host_mode,
                       std::mt19937& rng, int fixed_gap=0) {
    Result r{}; r.words=0; r.ok=true; r.host_ok=true;
    uint64_t c0=cycles;
    dut->start=1; dut->in_valid=0; dut->finish=0; dut->host_valid=0; tick(); dut->start=0;
    size_t hi=0;
    auto offer_host = [&]() { if (hi<32) { dut->host_valid=1; dut->host_byte=host[hi]; } else dut->host_valid=0; };
    auto drain_host = [&]() {  // feed the remaining host bytes with no message traffic
        while (hi<32) { offer_host(); dut->eval(); bool took=dut->host_ready; tick(); if (took) ++hi;
                        if (cycles-c0 > 200000000ULL) { fprintf(stderr,"timeout host\n"); r.ok=false; return; } }
        dut->host_valid=0; dut->eval();
        if (dut->host_ready) r.host_ok=false;   // must stay low after the 32nd byte
    };
    if (host_mode==0) drain_host();
    size_t i=0; int gap=0;
    while (i<msg.size()) {
        offer_host();
        if (gap>0) { dut->in_valid=0; dut->eval(); bool htook=dut->host_valid && dut->host_ready; tick(); --gap; if (htook) ++hi; continue; }
        dut->in_valid=1; dut->in_byte=msg[i];
        dut->eval();
        bool took = dut->in_ready;
        bool htook = dut->host_valid && dut->host_ready;
        tick();
        if (took) { ++i; if (gap_mode==1) gap = (rng()%4==0) ? (int)(rng()%40) : 0; else if (gap_mode==2) gap=fixed_gap; }
        if (htook) ++hi;
        if (cycles-c0 > 200000000ULL) { fprintf(stderr,"timeout feeding\n"); r.ok=false; return r; }
    }
    dut->in_valid=0;
    drain_host();
    dut->finish=1;
    uint64_t c1=cycles;
    int guard=0;
    while (!dut->done) {
        tick();
        if (dut->digest_valid) { if (r.words<8) { r.d[r.words]=dut->digest_word; r.h[r.words]=dut->host_word; } r.words++; }
        if (++guard>2000000) { fprintf(stderr,"timeout finishing\n"); r.ok=false; break; }
    }
    // A few extra cycles: digest_valid must not fire again.
    for (int k=0;k<20;++k){ tick(); if (dut->digest_valid) r.words++; }
    dut->finish=0;
    r.cyc_total=cycles-c0; r.cyc_final=cycles-c1;
    return r;
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    dut = new Vbitgpt_sha256_serial;
    dut->clk=0; dut->rst_n=0; dut->start=0; dut->in_valid=0; dut->in_byte=0; dut->finish=0;
    dut->host_valid=0; dut->host_byte=0;
    tick(); tick(); dut->rst_n=1; tick();
    std::mt19937 rng(1337);
    int fails=0, total=0, host_words=0;

    auto check = [&](const char* name, const std::vector<uint8_t>& msg, int gap_mode, int fixed_gap, int host_mode, bool verbose) {
        uint32_t ref[8]; sha256_ref(msg, ref);
        uint8_t host[32]; for (auto& b: host) b=(uint8_t)rng();
        uint32_t href[8]; for (int w=0;w<8;++w) href[w]=(uint32_t)host[4*w]<<24|(uint32_t)host[4*w+1]<<16|(uint32_t)host[4*w+2]<<8|host[4*w+3];
        Result r = run_hash(msg, host, gap_mode, host_mode, rng, fixed_gap);
        bool digest_ok = r.ok && r.words==8 && memcmp(r.d, ref, 32)==0;
        bool host_ok = r.host_ok && r.words==8 && memcmp(r.h, href, 32)==0;
        if (host_ok) host_words += 8;
        bool ok = digest_ok && host_ok;
        total++; if (!ok) fails++;
        if (verbose || !ok)
            printf("%-34s len=%7zu gap=%d host_mode=%d %s dut=%s ref=%s host=%s words=%d cycles=%llu final=%llu\n", name, msg.size(), gap_mode, host_mode,
                   ok?"PASS":"FAIL", hex(r.d).c_str(), hex(ref).c_str(), host_ok?"ok":"BAD", r.words,
                   (unsigned long long)r.cyc_total, (unsigned long long)r.cyc_final);
        return ok;
    };

    // FIPS 180-4 / well-known vectors (expected digests hard-coded as well).
    struct KV { const char* name; std::string msg; const char* digest; };
    std::vector<KV> known = {
        {"empty", "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"fips-56", "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
        {"fips-112", "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu", "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"},
    };
    for (auto& k : known) {
        std::vector<uint8_t> m(k.msg.begin(), k.msg.end());
        uint32_t ref[8]; sha256_ref(m, ref);
        if (hex(ref) != k.digest) { printf("REFERENCE MISMATCH on %s\n", k.name); fails++; }
        check(k.name, m, 0, 0, 0, true);
    }
    // Every length 0..200 (covers both padding cases and the 55/56/63/64 edges), back-to-back bytes;
    // the host digest alternates between arriving first and being offered alongside the message.
    for (size_t n=0;n<=200;++n) { std::vector<uint8_t> m(n); for (auto& b: m) b=(uint8_t)rng(); check("len-sweep", m, 0, 0, (int)(n%2), false); }
    // Random lengths with random gaps and with fixed 1-cycle gap (write-port arbitration).
    for (int k=0;k<60;++k) { size_t n=rng()%700; std::vector<uint8_t> m(n); for (auto& b: m) b=(uint8_t)rng(); check("random-gaps", m, 1, 0, 1, false); }
    for (int k=0;k<20;++k) { size_t n=rng()%300; std::vector<uint8_t> m(n); for (auto& b: m) b=(uint8_t)rng(); check("fixed-gap-1", m, 2, 1, 1, false); }
    // The pinned model image.
    {
        std::ifstream f(argc>1?argv[1]:"model_image.bin", std::ios::binary);
        std::vector<uint8_t> img((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        printf("model image bytes=%zu\n", img.size());
        // The image is the F1 pin: its reference digest must be the tracked
        // identity, so a wrong or truncated image fails here, not silently.
        uint32_t iref[8]; sha256_ref(img, iref);
        if (img.size() != 27312 || hex(iref) != "a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b") { printf("MODEL IMAGE IS NOT THE PINNED IMAGE\n"); fails++; }
        check("model_image back-to-back", img, 0, 0, 1, true);
        check("model_image uart-1Mbaud-pace", img, 2, 119, 0, true);  // 120 cycles per byte at 12 MHz / 1 Mbaud
    }
    // Restart mid-message: start a hash, feed 100 bytes, restart, hash 'abc'.
    {
        std::vector<uint8_t> junk(100, 0x55);
        dut->start=1; tick(); dut->start=0;
        for (auto b: junk){ dut->in_valid=1; dut->in_byte=b; dut->eval(); tick(); }
        dut->in_valid=0;
        std::vector<uint8_t> m={'a','b','c'};
        check("restart-after-partial", m, 0, 0, 0, true);
    }
    printf("EBR same-address read/write collisions: %llu\n", (unsigned long long)collisions);
    if (collisions) fails++;
    printf("SHA_TB=%s total=%d fails=%d host_words=%d\n", fails?"FAIL":"PASS", total, fails, host_words);
    delete dut;
    return fails?1:0;
}
