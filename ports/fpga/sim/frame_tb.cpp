// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Verilator testbench for the F6 transport blocks: bitgpt_crc16,
// bitgpt_slip_rx, bitgpt_slip_tx, bitgpt_frame_rx and bitgpt_frame_tx, driven
// through the real UARTs by bit-banging both serial lines at CLKS_PER_BIT
// cycles per bit, 8N1, LSB first.
//
// The CRC is implemented a second time here, in C, and every checksum the
// device computes is cross-checked against it; the C implementation is itself
// pinned by the two known answers of PROTOCOL.md:117-119 -- "123456789" gives
// 0x29B1 and the empty message gives 0xFFFF -- which the RTL core is also
// asked for directly through the sim top's bare bitgpt_crc16.
//
// The discard obligation of PROTOCOL.md:1198-1200, "must fail on any extra,
// missing, or blank device output", is enforced two ways: every case compares
// the exact set of frames delivered and bytes transmitted against its
// expectation, and every one of the nine discard cases is followed by twenty
// byte times in which the device's transmit line must not move at all.
#include "Vbitgpt_frame_sim_top.h"
#include "verilated.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#ifndef F6_CLKS_PER_BIT
#define F6_CLKS_PER_BIT 434
#endif
static const unsigned CLKS = F6_CLKS_PER_BIT;

static const uint8_t SLIP_END     = 0xc0;
static const uint8_t SLIP_ESC     = 0xdb;
static const uint8_t SLIP_ESC_END = 0xdc;
static const uint8_t SLIP_ESC_ESC = 0xdd;

static long g_cases = 0;
static long g_crc = 0;
static long g_discards = 0;
static long g_escapes = 0;
static const char* g_case = "startup";

static void fail(const std::string& msg) {
    fprintf(stderr, "F6_FRAME=FAIL case=%s %s\n", g_case, msg.c_str());
    exit(1);
}

static std::string num(long long v) { return std::to_string(v); }

static std::string hex16(unsigned v) {
    char b[8];
    snprintf(b, sizeof b, "%04x", v & 0xffff);
    return std::string(b);
}

// ---------------------------------------------------------------- CRC in C
// CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, no final XOR.
static uint16_t crc16(const uint8_t* d, size_t n) {
    uint16_t c = 0xffff;
    for (size_t i = 0; i < n; i++) {
        c = (uint16_t)(c ^ ((uint16_t)d[i] << 8));
        for (int b = 0; b < 8; b++)
            c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}
static uint16_t crc16v(const std::vector<uint8_t>& v) { return crc16(v.data(), v.size()); }

// ------------------------------------------------------------ frame helpers
// The unescaped frame of PROTOCOL.md:112 with a correct CRC over
// TYPE | SEQ | LEN | PAYLOAD.  len_field is written as given so a caller can
// build the LEN disagreements section 10 asks for.
static std::vector<uint8_t> build(uint8_t type, uint8_t seq, uint16_t len_field,
                                  const std::vector<uint8_t>& pay) {
    std::vector<uint8_t> v;
    v.push_back(type);
    v.push_back(seq);
    v.push_back((uint8_t)(len_field >> 8));
    v.push_back((uint8_t)(len_field & 0xff));
    v.insert(v.end(), pay.begin(), pay.end());
    const uint16_t c = crc16v(v);
    v.push_back((uint8_t)(c >> 8));
    v.push_back((uint8_t)(c & 0xff));
    return v;
}

static std::vector<uint8_t> slip(const std::vector<uint8_t>& raw, bool trailing_end = true) {
    std::vector<uint8_t> v;
    for (uint8_t b : raw) {
        if (b == SLIP_END) { v.push_back(SLIP_ESC); v.push_back(SLIP_ESC_END); }
        else if (b == SLIP_ESC) { v.push_back(SLIP_ESC); v.push_back(SLIP_ESC_ESC); }
        else v.push_back(b);
    }
    if (trailing_end) v.push_back(SLIP_END);
    return v;
}

static long count_esc(const std::vector<uint8_t>& v) {
    long n = 0;
    for (uint8_t b : v) if (b == SLIP_ESC) n++;
    return n;
}

struct RxFrame {
    uint8_t  type = 0;
    uint8_t  seq = 0;
    uint16_t len = 0;
    bool     len_ok = false;
    bool     crc_ok = false;
    std::vector<uint8_t> pay;
};

struct TxFrame {
    uint8_t  type = 0;
    uint8_t  seq = 0;
    uint16_t len = 0;
    std::vector<uint8_t> pay;
};

// ------------------------------------------------------------------ harness
struct Harness {
    Vbitgpt_frame_sim_top* dut = nullptr;
    uint64_t cycles = 0;

    // host -> device line driver
    std::deque<uint8_t> line_q;
    int      lb_bit = -1;          // bit index inside the character, -1 idle
    unsigned lb_phase = 0;
    uint16_t lb_shift = 0;         // {stop, data[7:0], start}, sent LSB first

    // device -> host line monitor
    uint8_t  m_prev = 1;
    int      m_state = 0;
    unsigned m_phase = 0;
    int      m_bit = 0;
    uint8_t  m_byte = 0;
    std::vector<uint8_t> wire_out;
    bool     tx_moved = false;

    std::vector<RxFrame> frames;
    bool     auto_drain = true;
    unsigned exp_dropped = 0;

    void tick() {
        if (lb_bit < 0 && !line_q.empty()) {
            const uint8_t b = line_q.front();
            line_q.pop_front();
            lb_shift = (uint16_t)((1u << 9) | ((unsigned)b << 1));
            lb_bit = 0;
            lb_phase = 0;
        }
        dut->rx = (lb_bit >= 0) ? (uint8_t)((lb_shift >> lb_bit) & 1u) : (uint8_t)1;

        dut->clk = 1; dut->eval();
        dut->clk = 0; dut->eval();
        cycles++;

        if (lb_bit >= 0 && ++lb_phase == CLKS) {
            lb_phase = 0;
            if (++lb_bit == 10) lb_bit = -1;
        }

        const uint8_t t = dut->tx ? 1 : 0;
        if (!t) tx_moved = true;
        const unsigned half = CLKS / 2;
        if (m_state == 0) {
            if (m_prev == 1 && t == 0) { m_state = 1; m_phase = 0; m_bit = 0; m_byte = 0; }
        } else {
            m_phase++;
            if (m_phase == half) {
                if (t != 0) fail("device start bit sampled high");
            } else if (m_bit < 8 && m_phase == half + (unsigned)(m_bit + 1) * CLKS) {
                m_byte = (uint8_t)(m_byte | (uint8_t)(t << m_bit));
                m_bit++;
            } else if (m_bit == 8 && m_phase == half + 9u * CLKS) {
                if (t != 1) fail("device stop bit sampled low");
                wire_out.push_back(m_byte);
                m_state = 0;
            }
        }
        m_prev = t;

        if (dut->rx_frame_err) fail("uart receiver reported a framing error on a clean line");
    }

    void drain() {
        RxFrame f;
        f.type   = dut->frame_type;
        f.seq    = dut->frame_seq;
        f.len    = dut->frame_len;
        f.len_ok = dut->frame_len_ok != 0;
        f.crc_ok = dut->frame_crc_ok != 0;
        const unsigned n = (f.len > 250) ? 250u : (unsigned)f.len;
        for (unsigned i = 0; i < n; i++) {
            dut->pay_addr = (uint8_t)i;
            tick();
            f.pay.push_back(dut->pay_data);
        }
        dut->frame_consume = 1;
        tick();
        dut->frame_consume = 0;
        frames.push_back(f);
    }

    void step() {
        tick();
        if (auto_drain && dut->frame_valid) drain();
    }

    void pump(uint64_t n) { for (uint64_t i = 0; i < n; i++) step(); }

    void put(const std::vector<uint8_t>& v) {
        g_escapes += count_esc(v);
        for (uint8_t b : v) line_q.push_back(b);
    }

    // run the queued line out, then settle for `extra` byte times
    void flush_line(int extra = 2) {
        uint64_t guard = 0;
        while (!line_q.empty() || lb_bit >= 0) {
            step();
            if (++guard > 40000000ULL) fail("host line never drained");
        }
        pump((uint64_t)extra * 10u * CLKS);
    }

    void begin(const char* name) {
        g_case = name;
        g_cases++;
        wire_out.clear();
        frames.clear();
        tx_moved = false;
    }

    void silence(int byte_times) {
        const size_t bytes_before = wire_out.size();
        const size_t frames_before = frames.size();
        tx_moved = false;
        pump((uint64_t)byte_times * 10u * CLKS);
        if (tx_moved) fail("device drove its transmit line during the silence window");
        if (wire_out.size() != bytes_before) fail("device emitted a byte during the silence window");
        if (frames.size() != frames_before) fail("a frame was delivered during the silence window");
    }

    void expect_dropped(unsigned delta) {
        exp_dropped += delta;
        const unsigned got = dut->dropped_frames;
        if (got != exp_dropped)
            fail("dropped_frames=" + num(got) + " expected=" + num(exp_dropped));
    }

    void expect_silent_rx() {
        if (!frames.empty())
            fail("frame delivered where PROTOCOL.md:1181-1190 requires a discard");
        if (!wire_out.empty()) fail("device emitted a byte for a discarded frame");
    }

    void expect_one(uint8_t type, uint8_t seq, uint16_t len, const std::vector<uint8_t>& pay) {
        if (frames.size() != 1) fail("expected exactly 1 frame, got " + num((long long)frames.size()));
        const RxFrame& f = frames[0];
        if (f.type != type) fail("frame_type=" + num(f.type) + " expected=" + num(type));
        if (f.seq != seq) fail("frame_seq=" + num(f.seq) + " expected=" + num(seq));
        if (f.len != len) fail("frame_len=" + num(f.len) + " expected=" + num(len));
        if (!f.len_ok) fail("frame_len_ok low on a delivered frame");
        if (!f.crc_ok) fail("frame_crc_ok low on a delivered frame");
        if (f.pay.size() != pay.size())
            fail("payload size " + num((long long)f.pay.size()) + " expected " + num((long long)pay.size()));
        for (size_t i = 0; i < pay.size(); i++)
            if (f.pay[i] != pay[i])
                fail("payload byte " + num((long long)i) + " is " + num(f.pay[i]) + " expected " + num(pay[i]));
        if (!wire_out.empty()) fail("device emitted a byte for a receive-only case");
        g_crc++;   // the device's CRC engine agreed with the C implementation
    }

    // send a frame out of bitgpt_frame_tx and wait until the trailing END is gone
    void tx_send(uint8_t type, uint8_t seq, const std::vector<uint8_t>& pay) {
        for (size_t i = 0; i < pay.size(); i++) {
            dut->tx_wr_en = 1;
            dut->tx_wr_addr = (uint8_t)(i & 0x7f);
            dut->tx_wr_data = pay[i];
            step();
        }
        dut->tx_wr_en = 0;
        dut->tx_type = type;
        dut->tx_seq = seq;
        dut->tx_len = (uint8_t)pay.size();
        dut->tx_send = 1;
        step();
        dut->tx_send = 0;
        uint64_t guard = 0;
        while (dut->tx_busy) {
            step();
            if (++guard > 40000000ULL) fail("tx_busy never fell");
        }
        pump(2ULL * 10u * CLKS);
    }
};

// Decode what the device put on the wire: exactly one frame, one trailing END,
// no stray END, legal escapes, self-consistent LEN, correct CRC.
static TxFrame decode_tx(const std::vector<uint8_t>& w) {
    if (w.empty()) fail("device transmitted nothing");
    if (w.back() != SLIP_END) fail("device frame does not end with END");
    for (size_t i = 0; i + 1 < w.size(); i++)
        if (w[i] == SLIP_END) fail("stray END inside the device frame at " + num((long long)i));
    g_escapes += count_esc(w);

    std::vector<uint8_t> raw;
    for (size_t i = 0; i + 1 < w.size(); i++) {
        if (w[i] == SLIP_ESC) {
            if (i + 2 >= w.size()) fail("device frame ends on a dangling ESC");
            const uint8_t n = w[i + 1];
            if (n == SLIP_ESC_END) raw.push_back(SLIP_END);
            else if (n == SLIP_ESC_ESC) raw.push_back(SLIP_ESC);
            else fail("device emitted ESC followed by " + num(n));
            i++;
        } else {
            raw.push_back(w[i]);
        }
    }
    if (raw.size() < 6) fail("device frame is " + num((long long)raw.size()) + " unescaped bytes, below 6");
    TxFrame f;
    f.type = raw[0];
    f.seq  = raw[1];
    f.len  = (uint16_t)(((uint16_t)raw[2] << 8) | raw[3]);
    if ((size_t)f.len + 6 != raw.size())
        fail("device LEN=" + num(f.len) + " against " + num((long long)raw.size()) + " unescaped bytes");
    f.pay.assign(raw.begin() + 4, raw.end() - 2);
    const uint16_t want = crc16(raw.data(), raw.size() - 2);
    const uint16_t got = (uint16_t)(((uint16_t)raw[raw.size() - 2] << 8) | raw[raw.size() - 1]);
    if (want != got) fail("device CRC=" + hex16(got) + " expected=" + hex16(want));
    g_crc++;
    // the whole frame including its CRC must leave the generator at zero
    if (crc16v(raw) != 0) fail("residue over the device frame is not zero");
    g_crc++;
    return f;
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Harness h;
    h.dut = new Vbitgpt_frame_sim_top;
    Vbitgpt_frame_sim_top* d = h.dut;

    d->clk = 0; d->rst_n = 0; d->rx = 1;
    d->frame_consume = 0; d->pay_addr = 0;
    d->tx_wr_en = 0; d->tx_wr_addr = 0; d->tx_wr_data = 0;
    d->tx_send = 0; d->tx_type = 0; d->tx_seq = 0; d->tx_len = 0;
    d->kat_clear = 0; d->kat_valid = 0; d->kat_byte = 0;
    d->eval();
    for (int i = 0; i < 8; i++) { d->clk = 1; d->eval(); d->clk = 0; d->eval(); }
    d->rst_n = 1;
    h.pump(2ULL * 10u * CLKS);

    // ------------------------------------------------------------------
    // Group 1: the CRC known answers, in C and in the RTL core itself.
    // ------------------------------------------------------------------
    h.begin("crc/c_kat_123456789");
    {
        const uint8_t m[9] = {'1','2','3','4','5','6','7','8','9'};
        const uint16_t c = crc16(m, 9);
        if (c != 0x29b1) fail("C CRC of \"123456789\" is " + hex16(c) + " expected=29b1");
        g_crc++;
    }

    h.begin("crc/c_kat_empty");
    {
        const uint16_t c = crc16(nullptr, 0);
        if (c != 0xffff) fail("C CRC of the empty message is " + hex16(c) + " expected=ffff");
        g_crc++;
    }

    h.begin("crc/rtl_kat_empty");
    {
        d->kat_clear = 1; h.tick(); d->kat_clear = 0; h.tick();
        if (d->kat_crc != 0xffff)
            fail("RTL CRC of the empty message is " + hex16(d->kat_crc) + " expected=ffff");
        g_crc++;
    }

    h.begin("crc/rtl_kat_123456789");
    {
        const uint8_t m[9] = {'1','2','3','4','5','6','7','8','9'};
        d->kat_clear = 1; h.tick(); d->kat_clear = 0;
        for (int i = 0; i < 9; i++) { d->kat_valid = 1; d->kat_byte = m[i]; h.tick(); }
        d->kat_valid = 0; h.tick();
        if (d->kat_crc != 0x29b1)
            fail("RTL CRC of \"123456789\" is " + hex16(d->kat_crc) + " expected=29b1");
        g_crc++;
    }

    h.begin("crc/rtl_matches_c");
    {
        uint32_t s = 0x51ce1u;
        for (int t = 0; t < 32; t++) {
            std::vector<uint8_t> m;
            s = s * 1103515245u + 12345u;
            const int n = (int)((s >> 13) % 64u);
            for (int i = 0; i < n; i++) { s = s * 1103515245u + 12345u; m.push_back((uint8_t)(s >> 16)); }
            d->kat_clear = 1; h.tick(); d->kat_clear = 0;
            for (uint8_t b : m) { d->kat_valid = 1; d->kat_byte = b; h.tick(); }
            d->kat_valid = 0; h.tick();
            const uint16_t want = crc16v(m);
            if (d->kat_crc != want)
                fail("RTL CRC " + hex16(d->kat_crc) + " against C " + hex16(want) +
                     " over " + num(n) + " bytes");
            g_crc++;
        }
    }

    h.begin("crc/c_residue_zero");
    {
        // no final XOR and no reflection, so message||CRC leaves 0x0000; this
        // is the property bitgpt_frame_rx relies on instead of a delay line
        uint32_t s = 0xbeef1u;
        for (int t = 0; t < 64; t++) {
            std::vector<uint8_t> m;
            s = s * 1103515245u + 12345u;
            const int n = (int)((s >> 13) % 257u);
            for (int i = 0; i < n; i++) { s = s * 1103515245u + 12345u; m.push_back((uint8_t)(s >> 16)); }
            const uint16_t c = crc16v(m);
            m.push_back((uint8_t)(c >> 8));
            m.push_back((uint8_t)(c & 0xff));
            if (crc16v(m) != 0) fail("residue over a " + num(n) + "-byte message is not zero");
            g_crc++;
        }
    }

    // ------------------------------------------------------------------
    // Group 2: well-formed frames, received.
    // ------------------------------------------------------------------
    h.begin("rx/len0");
    {
        const std::vector<uint8_t> pay;
        h.put(slip(build(0x01, 0x11, 0, pay)));
        h.flush_line();
        h.expect_one(0x01, 0x11, 0, pay);
        h.expect_dropped(0);
    }

    h.begin("rx/len1");
    {
        const std::vector<uint8_t> pay = {0x5a};
        h.put(slip(build(0x02, 0x22, 1, pay)));
        h.flush_line();
        h.expect_one(0x02, 0x22, 1, pay);
        h.expect_dropped(0);
    }

    std::vector<uint8_t> pay250;
    for (int i = 0; i < 250; i++) pay250.push_back((uint8_t)i);   // contains 0xc0 and 0xdb

    h.begin("rx/len250_256_unescaped");
    {
        const std::vector<uint8_t> raw = build(0x03, 0x33, 250, pay250);
        if (raw.size() != 256) fail("built frame is " + num((long long)raw.size()) + " bytes, expected 256");
        h.put(slip(raw));
        h.flush_line();
        h.expect_one(0x03, 0x33, 250, pay250);
        h.expect_dropped(0);
    }

    h.begin("rx/escaped_payload");
    {
        const std::vector<uint8_t> pay = {SLIP_END, SLIP_ESC, 0x41, SLIP_ESC, SLIP_END, 0x00};
        h.put(slip(build(0x04, 0x44, (uint16_t)pay.size(), pay)));
        h.flush_line();
        h.expect_one(0x04, 0x44, (uint16_t)pay.size(), pay);
        h.expect_dropped(0);
    }

    h.begin("rx/leading_end");
    {
        const std::vector<uint8_t> pay = {0x11, 0x22};
        std::vector<uint8_t> w;
        w.push_back(SLIP_END);                            // the line flush of PROTOCOL.md:106
        const std::vector<uint8_t> f = slip(build(0x05, 0x55, 2, pay));
        w.insert(w.end(), f.begin(), f.end());
        h.put(w);
        h.flush_line();
        h.expect_one(0x05, 0x55, 2, pay);
        h.expect_dropped(0);
    }

    h.begin("rx/back_to_back");
    {
        std::vector<uint8_t> w;
        std::vector<std::vector<uint8_t>> pays = {
            {0xaa}, {0x01, 0x02, 0x03}, {SLIP_END, 0x7f}
        };
        for (int i = 0; i < 3; i++) {
            const std::vector<uint8_t> f = slip(build((uint8_t)(0x10 + i), (uint8_t)(0x60 + i),
                                                     (uint16_t)pays[i].size(), pays[i]));
            w.insert(w.end(), f.begin(), f.end());
        }
        h.put(w);
        h.flush_line();
        if (h.frames.size() != 3) fail("expected 3 frames, got " + num((long long)h.frames.size()));
        for (int i = 0; i < 3; i++) {
            const RxFrame& f = h.frames[(size_t)i];
            if (f.type != (uint8_t)(0x10 + i) || f.seq != (uint8_t)(0x60 + i) ||
                f.len != (uint16_t)pays[(size_t)i].size() || f.pay != pays[(size_t)i])
                fail("back-to-back frame " + num(i) + " mismatched");
            if (!f.len_ok || !f.crc_ok) fail("back-to-back frame " + num(i) + " flags low");
            g_crc++;
        }
        if (!h.wire_out.empty()) fail("device emitted a byte for a receive-only case");
        h.expect_dropped(0);
    }

    // ------------------------------------------------------------------
    // Group 3: the nine discards.  Seven are the list of PROTOCOL.md:1183-1190
    // one for one; the eighth is the empty frame of PROTOCOL.md:105-107 in its
    // leading-END form and the ninth is a long over-256 run.  Each is followed
    // by twenty byte times of enforced silence.
    // ------------------------------------------------------------------
    h.begin("discard/crc_mismatch");            // PROTOCOL.md:1183
    {
        std::vector<uint8_t> raw = build(0x06, 0x66, 3, {1, 2, 3});
        raw[raw.size() - 1] = (uint8_t)(raw[raw.size() - 1] ^ 0xff);
        h.put(slip(raw));
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
        g_discards++;
        g_crc++;
    }

    h.begin("discard/early_end");               // PROTOCOL.md:1184
    {
        const std::vector<uint8_t> raw = build(0x07, 0x77, 4, {1, 2, 3, 4});
        std::vector<uint8_t> cut(raw.begin(), raw.begin() + 5);   // truncated to 5 bytes
        h.put(slip(cut));
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
        g_discards++;
    }

    h.begin("discard/len_disagrees_with_count");  // PROTOCOL.md:1185
    {
        const std::vector<uint8_t> raw = build(0x08, 0x88, 5, {1, 2, 3});   // LEN 5, 3 payload bytes
        if (raw.size() != 9) fail("built frame is " + num((long long)raw.size()) + " bytes, expected 9");
        h.put(slip(raw));
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
        g_discards++;
    }

    h.begin("discard/len_above_250");           // PROTOCOL.md:1186
    {
        const std::vector<uint8_t> raw = build(0x09, 0x99, 0x0fff, {});   // 6 bytes, CRC good
        if (raw.size() != 6) fail("built frame is " + num((long long)raw.size()) + " bytes, expected 6");
        h.put(slip(raw));
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
        g_discards++;
    }

    h.begin("discard/bad_escape");              // PROTOCOL.md:1187
    {
        std::vector<uint8_t> w = {0x0a, 0xaa, SLIP_ESC, 0x41, 0x03, SLIP_END};
        h.put(w);
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
        g_discards++;
    }

    std::vector<uint8_t> pay251;
    for (int i = 0; i < 251; i++) pay251.push_back((uint8_t)(0x40 + (i % 0x30)));

    h.begin("discard/over_256_unescaped");      // PROTOCOL.md:1188-1189
    {
        const std::vector<uint8_t> raw = build(0x0b, 0xbb, 251, pay251);
        if (raw.size() != 257) fail("built frame is " + num((long long)raw.size()) + " bytes, expected 257");
        h.put(slip(raw));
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
        g_discards++;
    }

    h.begin("discard/empty_frame");             // PROTOCOL.md:1190
    {
        h.put({SLIP_END, SLIP_END});
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(0);                    // an empty frame is ignored, not an error
        g_discards++;
    }

    h.begin("discard/empty_after_leading_end"); // PROTOCOL.md:105-107
    {
        h.put({SLIP_END});
        h.flush_line(5);
        h.put({SLIP_END});
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(0);
        g_discards++;
    }

    h.begin("discard/oversize_run_300");        // PROTOCOL.md:1188-1189, a long run
    {
        std::vector<uint8_t> w;
        for (int i = 0; i < 300; i++) w.push_back((uint8_t)(0x20 + (i % 0x60)));
        w.push_back(SLIP_END);
        h.put(w);
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
        g_discards++;
    }

    // ------------------------------------------------------------------
    // Group 4: recovery and the size boundary.
    // ------------------------------------------------------------------
    h.begin("rx/recover_after_discards");
    {
        const std::vector<uint8_t> pay = {0xde, 0xad};
        h.put(slip(build(0x0c, 0xcc, 2, pay)));
        h.flush_line();
        h.expect_one(0x0c, 0xcc, 2, pay);
        h.expect_dropped(0);
    }

    h.begin("rx/esc_then_end_is_a_violation");
    {
        // an ESC immediately followed by END: PROTOCOL.md:1187 discards, and
        // that END is itself the boundary, so the next frame is clean
        std::vector<uint8_t> w = {0x0d, 0x11, SLIP_ESC, SLIP_END};
        h.put(w);
        h.flush_line();
        h.expect_silent_rx();
        h.silence(20);
        h.expect_dropped(1);
    }

    h.begin("rx/recover_after_esc_then_end");
    {
        const std::vector<uint8_t> pay = {0xbe, 0xef, SLIP_ESC};
        h.put(slip(build(0x0e, 0xee, 3, pay)));
        h.flush_line();
        h.expect_one(0x0e, 0xee, 3, pay);
        h.expect_dropped(0);
    }

    h.begin("rx/257_discarded_then_256_accepted");
    {
        std::vector<uint8_t> w = slip(build(0x0f, 0x01, 251, pay251));   // 257 unescaped
        const std::vector<uint8_t> good = slip(build(0x1f, 0x02, 250, pay250));   // 256 unescaped
        w.insert(w.end(), good.begin(), good.end());
        h.put(w);
        h.flush_line();
        h.expect_one(0x1f, 0x02, 250, pay250);
        h.expect_dropped(1);
    }

    h.begin("rx/unconsumed_frame_is_dropped");
    {
        // stop and wait, PROTOCOL.md:914-926: a frame arriving while the
        // previous one is still unconsumed is discarded and counted
        const std::vector<uint8_t> first = {0x71, 0x72};
        const std::vector<uint8_t> second = {0x81, 0x82, 0x83};
        h.auto_drain = false;
        h.put(slip(build(0x20, 0xa1, 2, first)));
        h.flush_line();
        if (!d->frame_valid) fail("the first frame was not delivered");
        h.put(slip(build(0x21, 0xa2, 3, second)));
        h.flush_line();
        if (!d->frame_valid) fail("frame_valid dropped while the frame was unconsumed");
        if (d->frame_type != 0x20 || d->frame_seq != 0xa1 || d->frame_len != 2)
            fail("the held frame's fields were overwritten by the colliding frame");
        h.drain();
        h.auto_drain = true;
        h.expect_one(0x20, 0xa1, 2, first);
        h.expect_dropped(1);
    }

    h.begin("rx/accepts_again_after_collision");
    {
        const std::vector<uint8_t> pay = {0x90};
        h.put(slip(build(0x22, 0xa3, 1, pay)));
        h.flush_line();
        h.expect_one(0x22, 0xa3, 1, pay);
        h.expect_dropped(0);
    }

    // ------------------------------------------------------------------
    // Group 5: transmit.
    // ------------------------------------------------------------------
    auto tx_check = [&](const char* name, uint8_t type, uint8_t seq,
                        const std::vector<uint8_t>& pay) {
        h.begin(name);
        h.tx_send(type, seq, pay);
        const TxFrame f = decode_tx(h.wire_out);
        if (f.type != type) fail("tx type=" + num(f.type) + " expected=" + num(type));
        if (f.seq != seq) fail("tx seq=" + num(f.seq) + " expected=" + num(seq));
        if (f.len != (uint16_t)pay.size())
            fail("tx len=" + num(f.len) + " expected=" + num((long long)pay.size()));
        if (f.pay != pay) fail("tx payload mismatch");
        if (!h.frames.empty()) fail("a frame was received during a transmit-only case");
        return f;
    };

    tx_check("tx/len0", 0x81, 0x01, {});
    tx_check("tx/len1", 0x82, 0x02, {0x7e});

    {
        std::vector<uint8_t> pay64;
        for (int i = 0; i < 64; i++) pay64.push_back((uint8_t)(0xf0 - i));
        tx_check("tx/len64_hello_ack", 0x83, 0x03, pay64);   // the largest reply the protocol defines
    }

    {
        std::vector<uint8_t> pay122;
        for (int i = 0; i < 122; i++) pay122.push_back((uint8_t)(i * 7 + 3));
        tx_check("tx/len122_max", 0x84, 0x04, pay122);       // the 128-byte staging budget
    }

    tx_check("tx/escaped_payload", 0x85, 0x05,
             {SLIP_END, SLIP_ESC, 0x00, SLIP_ESC_END, SLIP_ESC_ESC, SLIP_END, SLIP_ESC});

    // frames whose CRC bytes themselves are 0xC0 or 0xDB and must be escaped
    {
        struct Want { const char* name; int which; uint8_t val; };
        const Want wants[4] = {
            {"tx/crc_high_is_end", 0, SLIP_END},
            {"tx/crc_low_is_end",  1, SLIP_END},
            {"tx/crc_high_is_esc", 0, SLIP_ESC},
            {"tx/crc_low_is_esc",  1, SLIP_ESC},
        };
        for (const Want& w : wants) {
            bool found = false;
            uint8_t seq = 0, p0 = 0, p1 = 0;
            for (int s = 0; s < 256 && !found; s++) {
                for (int a = 0; a < 256 && !found; a++) {
                    for (int b = 0; b < 256 && !found; b++) {
                        const std::vector<uint8_t> raw = {0x86, (uint8_t)s, 0x00, 0x02,
                                                          (uint8_t)a, (uint8_t)b};
                        const uint16_t c = crc16v(raw);
                        const uint8_t byte = (w.which == 0) ? (uint8_t)(c >> 8) : (uint8_t)(c & 0xff);
                        if (byte == w.val) {
                            found = true; seq = (uint8_t)s; p0 = (uint8_t)a; p1 = (uint8_t)b;
                        }
                    }
                }
            }
            if (!found) fail(std::string("no frame found whose CRC byte is the wanted delimiter"));
            const std::vector<uint8_t> pay = {p0, p1};
            const TxFrame f = tx_check(w.name, 0x86, seq, pay);
            (void)f;
            // the escape must actually be on the wire: the raw CRC byte value
            // may not appear unescaped anywhere before the trailing END
            bool escaped = false;
            for (size_t i = 0; i + 1 < h.wire_out.size(); i++)
                if (h.wire_out[i] == SLIP_ESC &&
                    h.wire_out[i + 1] == (w.val == SLIP_END ? SLIP_ESC_END : SLIP_ESC_ESC))
                    escaped = true;
            if (!escaped) fail("the CRC byte was not escaped on the wire");
        }
    }

    h.begin("tx/send_while_busy_is_ignored");
    {
        // a long enough frame that the eight ignored sends all land while the
        // first one is still on the wire
        std::vector<uint8_t> pay;
        for (int i = 0; i < 60; i++) pay.push_back((uint8_t)(i * 3 + 1));
        for (size_t i = 0; i < pay.size(); i++) {
            d->tx_wr_en = 1; d->tx_wr_addr = (uint8_t)i; d->tx_wr_data = pay[i];
            h.step();
        }
        d->tx_wr_en = 0;
        d->tx_type = 0x87; d->tx_seq = 0x07; d->tx_len = (uint8_t)pay.size();
        d->tx_send = 1; h.step(); d->tx_send = 0;
        if (!d->tx_busy) fail("tx_busy did not rise after send");
        // eight further send pulses with different fields while busy
        for (int i = 0; i < 8; i++) {
            h.pump(3ULL * 10u * CLKS);
            d->tx_type = (uint8_t)(0x90 + i); d->tx_seq = (uint8_t)(0x50 + i); d->tx_len = 1;
            d->tx_send = 1; h.step(); d->tx_send = 0;
            if (!d->tx_busy) fail("tx_busy fell while a frame was still in flight");
        }
        uint64_t guard = 0;
        while (d->tx_busy) { h.step(); if (++guard > 40000000ULL) fail("tx_busy never fell"); }
        h.pump(20ULL * 10u * CLKS);   // nothing more may follow the ignored sends
        const TxFrame f = decode_tx(h.wire_out);
        if (f.type != 0x87 || f.seq != 0x07 || f.pay != pay)
            fail("the frame in flight was disturbed by the ignored sends");
    }

    // ------------------------------------------------------------------
    // Group 6: loopback.  Twenty pseudo-random frames leave through
    // bitgpt_frame_tx, are decoded and CRC-checked here, then the identical
    // escaped bytes are pushed back in through bitgpt_frame_rx.
    // ------------------------------------------------------------------
    {
        uint32_t lcg = 0x2026f6u;
        auto rnd = [&lcg]() -> uint8_t {
            lcg = lcg * 1103515245u + 12345u;
            return (uint8_t)(lcg >> 16);
        };
        for (int t = 0; t < 20; t++) {
            char name[32];
            snprintf(name, sizeof name, "loop/frame%02d", t);
            const uint8_t type = rnd();
            const uint8_t seq = rnd();
            const unsigned len = (unsigned)(rnd() % 41u);
            std::vector<uint8_t> pay;
            for (unsigned i = 0; i < len; i++) {
                const uint8_t r = rnd();
                // force the two delimiters in often enough to exercise escaping
                pay.push_back((i % 5u == 0u) ? (uint8_t)((r & 1u) ? SLIP_END : SLIP_ESC) : r);
            }
            h.begin(name);
            h.tx_send(type, seq, pay);
            const std::vector<uint8_t> wire = h.wire_out;
            const TxFrame f = decode_tx(wire);
            if (f.type != type || f.seq != seq || f.len != (uint16_t)len || f.pay != pay)
                fail("loopback transmit mismatch");
            if (!h.frames.empty()) fail("a frame was received during the transmit half");
            // now the same bytes back in
            h.wire_out.clear();
            for (uint8_t b : wire) h.line_q.push_back(b);
            h.flush_line();
            h.expect_one(type, seq, (uint16_t)len, pay);
            h.expect_dropped(0);
        }
    }

    h.begin("final/line_quiet");
    h.silence(20);

    if (g_discards != 9) {
        g_case = "final/discard_count";
        fail("discards=" + num(g_discards) + " expected=9");
    }

    printf("F6_FRAME=PASS cases=%ld crc=%ld discards=%ld escapes=%ld fails=0\n",
           g_cases, g_crc, g_discards, g_escapes);
    fflush(stdout);
    fprintf(stderr, "frame_tb: %llu cycles, %u clocks per bit, dropped_frames=%u\n",
            (unsigned long long)h.cycles, CLKS, (unsigned)d->dropped_frames);
    delete h.dut;
    return 0;
}
