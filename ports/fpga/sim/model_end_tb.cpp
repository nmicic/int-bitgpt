// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Fault-injection testbench for bitgpt_model_end_path:
// the pinned image with the right declaration passes; then each of the five
// MODEL_END checks is made to fail on its own, several at once report the
// first in PROTOCOL.md's order, an aborted load leaves the path usable, runs
// follow each other back to back, and the time from MODEL_END to the verdict
// is measured against the 500 ms budget at 12 MHz and at 50 MHz.
#include "Vbitgpt_model_end_path.h"
#include "verilated.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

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
static std::vector<uint8_t> sha256_ref(const std::vector<uint8_t>& msg) {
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
    std::vector<uint8_t> out(32);
    for (int i=0;i<8;++i) for (int j=0;j<4;++j) out[4*i+j]=(uint8_t)(H[i]>>(24-8*j));
    return out;
}
static std::string hex(const std::vector<uint8_t>& d){ std::string s; char b[3]; for (auto x: d){ snprintf(b,3,"%02x",x); s+=b; } return s; }

// ---- DUT driver ----------------------------------------------------------
static Vbitgpt_model_end_path* dut;
static uint64_t cycles = 0;
static void tick() { dut->clk=0; dut->eval(); dut->clk=1; dut->eval(); cycles++; }

struct Outcome { bool got=false; bool pass=false; int flags=0; int verdicts=0; std::vector<uint8_t> digest; uint64_t end_to_verdict=0; bool idle_after=false; };

// Sends one byte through the handshake, pacing each byte to at least `pace` cycles.
static bool send_byte(uint8_t b, int pace) {
    dut->byte_valid=1; dut->byte_data=b;
    int waited=0;
    for (;;) {
        dut->eval();
        bool took = dut->byte_ready;
        tick(); waited++;
        if (took) break;
        if (waited > 100000) { fprintf(stderr, "byte not accepted\n"); return false; }
    }
    dut->byte_valid=0;
    for (int i=1;i<pace;++i) tick();
    return true;
}

// One MODEL_BEGIN .. MODEL_END run.  abort_after >= 0 aborts after that many
// image bytes instead of finishing (no verdict expected).
static Outcome run(uint32_t declared, const std::vector<uint8_t>& host, const std::vector<uint8_t>& image,
                   int pace, long abort_after=-1) {
    Outcome o;
    std::vector<uint8_t> hdr = { (uint8_t)(declared>>24),(uint8_t)(declared>>16),(uint8_t)(declared>>8),(uint8_t)declared };
    hdr.insert(hdr.end(), host.begin(), host.end());
    auto watch = [&]() {
        if (dut->digest_valid) for (int j=0;j<4;++j) o.digest.push_back((uint8_t)(dut->digest_word>>(24-8*j)));
        if (dut->verdict_valid) { o.verdicts++; o.got=true; o.pass=dut->verdict_pass; o.flags=dut->verdict_flags; }
    };
    for (auto b: hdr) { if (!send_byte(b, pace)) return o; watch(); }
    if (!dut->loading) { fprintf(stderr, "not loading after the header\n"); return o; }
    for (size_t i=0;i<image.size();++i) {
        if (abort_after >= 0 && (long)i == abort_after) { dut->abort_run=1; tick(); dut->abort_run=0; tick(); o.idle_after = dut->idle; return o; }
        if (!send_byte(image[i], pace)) return o;
        watch();
    }
    dut->end_pulse=1; tick(); dut->end_pulse=0;
    uint64_t c0 = cycles;
    for (int guard=0; guard<400000 && !o.got; ++guard) { tick(); watch(); }
    o.end_to_verdict = cycles - c0;
    for (int k=0;k<200;++k) { tick(); watch(); }   // exactly one verdict pulse, then idle
    o.idle_after = dut->idle;
    return o;
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    std::ifstream f(argc>1?argv[1]:"model_image.bin", std::ios::binary);
    std::vector<uint8_t> img((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const std::vector<uint8_t> pinned = sha256_ref(img);
    const std::string PINNED = "a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b";
    int fails = 0;
    if (img.size() != 27312 || hex(pinned) != PINNED) { printf("MODEL IMAGE IS NOT THE PINNED IMAGE\n"); fails++; }
    const uint32_t N = (uint32_t)img.size();

    dut = new Vbitgpt_model_end_path;
    dut->clk=0; dut->rst_n=0; dut->byte_valid=0; dut->byte_data=0; dut->end_pulse=0; dut->abort_run=0;
    tick(); tick(); dut->rst_n=1; tick();

    auto flip = [&](size_t off, uint8_t x) { std::vector<uint8_t> v = img; v[off] ^= x; return v; };
    std::vector<uint8_t> garbage(32, 0x5a);
    std::vector<uint8_t> body_flip = flip(1000, 0x80);
    std::vector<uint8_t> fp_flip   = flip(100, 0x01);       // fingerprint field, offsets 96..103
    std::vector<uint8_t> short_img(img.begin(), img.begin()+27000);
    std::vector<uint8_t> one_less(img.begin(), img.end()-1);

    struct Case { const char* name; uint32_t declared; std::vector<uint8_t> host; std::vector<uint8_t> image; bool pass; int flags; int pace; };
    std::vector<Case> cases = {
        {"pass",                              N,   pinned,               img,       true,  0, 1},
        {"flipped-byte",                      N,   pinned,               body_flip, false, 1, 1},
        {"flipped-byte-host-recomputed",      N,   sha256_ref(body_flip),body_flip, false, 4, 1},
        {"wrong-declared-length",             N-1, sha256_ref(one_less), one_less,  false, 4, 1},
        {"short-receive",                     N,   pinned,               short_img, false, 8, 1},
        {"wrong-fingerprint",                 N,   sha256_ref(fp_flip),  fp_flip,   false, 2, 1},
        {"wrong-fingerprint-host-pinned",     N,   pinned,               fp_flip,   false, 2, 1},
        {"precedence-short+wrong-digest",     N,   garbage,              short_img, false, 8, 1},
        {"precedence-length+fingerprint",     N-1, garbage,              std::vector<uint8_t>(fp_flip.begin(), fp_flip.end()-1), false, 4, 1},
        {"precedence-fingerprint+hash",       N,   garbage,              fp_flip,   false, 2, 1},
        {"precedence-hash-before-identity",   N,   garbage,              body_flip, false, 1, 1},
        {"pass-paced-1Mbaud-12MHz",           N,   pinned,               img,       true,  0, 120},
        {"pass-paced-115200-12MHz",           N,   pinned,               img,       true,  0, 1042},
        {"pass-again-back-to-back",           N,   pinned,               img,       true,  0, 1},
    };
    uint64_t worst_end_to_verdict = 0;
    for (auto& c : cases) {
        Outcome o = run(c.declared, c.host, c.image, c.pace);
        bool ok = o.got && o.verdicts==1 && o.pass==c.pass && o.flags==c.flags && o.idle_after && o.digest.size()==32;
        if (ok && c.pass) ok = hex(o.digest) == PINNED;
        if (o.end_to_verdict > worst_end_to_verdict) worst_end_to_verdict = o.end_to_verdict;
        if (!ok) fails++;
        printf("%-36s %s verdict=%s flags=%d expected=%s/%d verdicts=%d end_to_verdict=%llu digest=%s\n", c.name, ok?"PASS":"FAIL",
               o.got?(o.pass?"P":"F"):"none", o.flags, c.pass?"P":"F", c.flags, o.verdicts,
               (unsigned long long)o.end_to_verdict, hex(o.digest).c_str());
    }
    // An aborted load, then a clean pass.
    {
        Outcome a = run(N, pinned, img, 1, 5000);
        Outcome o = run(N, pinned, img, 1);
        bool ok = !a.got && a.idle_after && o.got && o.verdicts==1 && o.pass && o.flags==0 && hex(o.digest)==PINNED;
        if (!ok) fails++;
        printf("%-36s %s abort_idle=%d abort_verdicts=%d then verdict=%s flags=%d\n", "abort-mid-load-then-pass", ok?"PASS":"FAIL",
               (int)a.idle_after, a.verdicts, o.got?(o.pass?"P":"F"):"none", o.flags);
    }
    // Budget: PROTOCOL.md section 12 allows 500 ms for MODEL_END.
    const uint64_t budget_12 = 6000000ULL, budget_50 = 25000000ULL;
    bool budget_ok = worst_end_to_verdict < budget_12 && worst_end_to_verdict < budget_50;
    if (!budget_ok) fails++;
    printf("MODEL_END_TB=%s cases=%zu fails=%d worst_end_to_verdict=%llu budget_12mhz=%llu budget_50mhz=%llu\n",
           fails?"FAIL":"PASS", cases.size()+1, fails, (unsigned long long)worst_end_to_verdict,
           (unsigned long long)budget_12, (unsigned long long)budget_50);
    delete dut;
    return fails?1:0;
}
