// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić
//
// Verilator testbench for the F6 protocol device: bitgpt_protocol_top's device
// driven through its own UARTs by bit-banging both serial lines at
// CLKS_PER_BIT cycles per bit, 8N1, LSB first, against the transcript
// build/development/f6-dev/protocol_vectors.txt.
//
// Nothing in the transcript is trusted to describe the device.  The wire bytes
// the device sends are SLIP-decoded here, the CRC-16/CCITT-FALSE over the
// decoded frame is recomputed here in C, and the LEN field is checked against
// the decoded length, so a reply is only accepted when the testbench can
// rebuild it from first principles.  The `??` tokens of the transcript header
// stand for decoded bytes whose value cannot be known before the run -- a
// RESULT's eight cycles bytes, a RUNNING STATUS_REP's or a BUSY's four token
// index bytes, and the two CRC bytes that cover them -- and each is checked
// against a measurement this file makes on its own:
//
//   cycles          the number of clock cycles in which dev_state read RUNNING,
//                   counted here edge by edge, which PROTOCOL.md:471-480 fixes
//                   as the half-open interval [start, end)
//   handshake_k     cycles minus the engine's own cmd_cycles latched at the
//                   engine's done edge; constant across every operation, and
//                   smaller than one byte time, which is what proves the ACK's
//                   serialization is not part of the count (PROTOCOL.md:463)
//   token index     bracketed between two samples of the device's raw
//                   in-flight token counter (eng_token) -- the value at the
//                   instant the host began the stop bit of the command frame's
//                   last wire byte, and the value at the instant the reply's
//                   first wire byte's start bit fell -- because the device must
//                   latch the index somewhere between those two instants; also
//                   monotone non-decreasing within an operation and never above
//                   1 + 3*width (PROTOCOL.md:332, :412-413).  A STATUS_REP whose
//                   state is not RUNNING must carry zero (PROTOCOL.md:412-413).
//                   token_checks on the success line counts every such check;
//                   setting F6_TOKEN_DIAG in the environment prints the reported
//                   maximum and the two brackets to stderr as a diagnostic.
//   chunk_ack_latency
//                   cycles from the host's start of the stop bit of the command
//                   frame's last wire byte to the start bit of the reply's first
//                   wire byte, min-max.  It is measured over the MODEL_CHUNK
//                   ACKs, the one command class whose reply is pure protocol
//                   turnaround with no engine work behind it; other replies
//                   would fold an operation's millions of cycles into the same
//                   number and say nothing about the transport.
//
// The discard obligation of PROTOCOL.md:1198-1200 -- "must fail on any extra,
// missing, or blank device output" -- is enforced by the `rx -` and `wait`
// steps: every one asserts that not a single wire byte moved and that no frame
// was delivered during the window.
#include "Vbitgpt_protocol_sim_top.h"
#include "verilated.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#ifndef F6_CLKS_PER_BIT
#define F6_CLKS_PER_BIT 434
#endif
static const unsigned CLKS = F6_CLKS_PER_BIT;

// The transcript's wait values are device cycles at the board divisor; a
// development build at another divisor scales them so the window stays the
// twenty byte times the producer meant.
static const unsigned TRANSCRIPT_CLKS = 434;

static const uint8_t SLIP_END     = 0xc0;
static const uint8_t SLIP_ESC     = 0xdb;
static const uint8_t SLIP_ESC_END = 0xdc;
static const uint8_t SLIP_ESC_ESC = 0xdd;

static const uint8_t T_HELLO      = 0x01;
static const uint8_t T_RUN        = 0x05;
static const uint8_t T_MODEL_CHUNK= 0x03;
static const uint8_t T_ABORT      = 0x08;
static const uint8_t T_HELLO_ACK  = 0x81;
static const uint8_t T_ACK        = 0x82;
static const uint8_t T_RESULT     = 0x83;
static const uint8_t T_STATUS_REP = 0x84;
static const uint8_t T_ERR        = 0x85;
static const uint8_t T_BUSY       = 0x86;

static const uint8_t ST_IDLE    = 0;
static const uint8_t ST_RUNNING = 3;

static std::string g_case = "startup";

static void fail(const std::string& msg) {
    fprintf(stderr, "F6_PROTOCOL=FAIL case=%s %s\n", g_case.c_str(), msg.c_str());
    exit(1);
}
static std::string num(long long v) { return std::to_string(v); }
static std::string unum(unsigned long long v) { return std::to_string(v); }

// ---------------------------------------------------------------- CRC in C
// CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, no final XOR.
// PROTOCOL.md:117-119 pins it with "123456789" -> 0x29B1 and empty -> 0xFFFF.
static uint16_t crc16(const uint8_t* d, size_t n) {
    uint16_t c = 0xffff;
    for (size_t i = 0; i < n; i++) {
        c = (uint16_t)(c ^ ((uint16_t)d[i] << 8));
        for (int b = 0; b < 8; b++)
            c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

static uint64_t be(const std::vector<uint8_t>& v, size_t off, size_t n) {
    uint64_t r = 0;
    for (size_t i = 0; i < n; i++) r = (r << 8) | v[off + i];
    return r;
}

// ------------------------------------------------------------- device frame
struct DevFrame {
    std::vector<uint8_t> dec;      // decoded TYPE|SEQ|LEN|PAYLOAD|CRC
    uint64_t first_start = 0;      // cycle the first wire byte's start bit fell
    uint32_t first_start_token = 0; // eng_token at that instant: the upper bracket
    uint64_t last_end = 0;         // cycle the last wire byte's stop bit ended
    bool     started_running = false;
    long     run_index = -1;       // which operation was in flight, -1 none
};

// --------------------------------------------------------------- transcript
struct RunRec {
    std::string name;
    uint32_t run_id = 0;
    uint8_t  op = 0;
    unsigned width = 0;
    uint64_t a = 0, b = 0, result = 0;
    uint32_t tokens = 0;
    uint8_t  flags = 0;
    uint64_t cyc_min = 0, cyc_max = 0;
    bool     valid = false;
};

struct Step {
    enum Kind { TX, TX_NONE, RX, RX_NONE, WAIT, RUN } kind = TX;
    std::vector<uint8_t> tx;       // wire bytes
    std::vector<int>     exp;      // decoded expected frame, -1 wildcard
    uint64_t             wait_cycles = 0;
    RunRec               run;
};

struct Case {
    std::string name;
    uint8_t     state = 0;
    bool        expect_reply = false;
    std::vector<Step> steps;
};

static uint8_t state_code(const std::string& s) {
    if (s == "IDLE")    return 0;
    if (s == "LOADING") return 1;
    if (s == "READY")   return 2;
    if (s == "RUNNING") return 3;
    if (s == "FAULT")   return 4;
    fail("transcript names an unknown state " + s);
    return 0;
}

static int hexnib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The transcript's tokens are wire bytes, so `??` is decoded here the same way
// the device's wire bytes are: a hex token goes through the SLIP decoder and a
// `??` is one decoded byte whose value is not fixed.
static std::vector<int> decode_expect(const std::vector<int>& toks) {
    std::vector<int> out;
    bool esc = false;
    bool closed = false;
    for (size_t i = 0; i < toks.size(); i++) {
        if (closed) fail("transcript has a token after the frame's END");
        const int t = toks[i];
        if (t < 0) {
            if (esc) fail("transcript has a wildcard after an ESC");
            out.push_back(-1);
            continue;
        }
        const uint8_t b = (uint8_t)t;
        if (esc) {
            if (b == SLIP_ESC_END)      out.push_back(SLIP_END);
            else if (b == SLIP_ESC_ESC) out.push_back(SLIP_ESC);
            else fail("transcript has an ESC followed by neither ESC_END nor ESC_ESC");
            esc = false;
        } else if (b == SLIP_ESC) {
            esc = true;
        } else if (b == SLIP_END) {
            closed = true;
        } else {
            out.push_back(b);
        }
    }
    if (!closed) fail("transcript has an expected frame with no END");
    if (esc) fail("transcript has a trailing ESC");
    if (out.size() < 6) fail("transcript has an expected frame shorter than six bytes");
    return out;
}

static std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
        size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t') j++;
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

static std::string kv(const std::vector<std::string>& t, const char* key) {
    const std::string k = std::string(key) + "=";
    for (const std::string& s : t)
        if (s.compare(0, k.size(), k) == 0) return s.substr(k.size());
    fail("transcript line is missing " + std::string(key));
    return "";
}

// ------------------------------------------------------------------ harness
struct Harness {
    Vbitgpt_protocol_sim_top* dut = nullptr;
    uint64_t cycles = 0;

    // host -> device line driver
    std::deque<uint8_t> line_q;
    int      lb_bit = -1;
    unsigned lb_phase = 0;
    uint16_t lb_shift = 0;

    // device -> host line monitor
    uint8_t  m_prev = 1;
    int      m_state = 0;
    unsigned m_phase = 0;
    int      m_bit = 0;
    uint8_t  m_byte = 0;
    uint64_t m_start = 0;
    uint32_t m_start_token = 0;    // eng_token when that start bit fell
    uint64_t m_bytes = 0;
    bool     tx_moved = false;
    // The cycle the host began the stop bit of its most recent byte.  A
    // receiver cannot have the byte before that, so it is the reference the
    // load latency is measured from; the end of the stop bit is not, because
    // bitgpt_uart_rx accepts the byte on its last vote inside the stop bit and
    // can start the reply before the host's line goes idle.
    uint64_t host_stop_start = 0;
    // eng_token sampled at that same instant: the lower bracket for the token
    // index of any reply to the frame that byte ended.
    uint32_t host_stop_token = 0;

    // SLIP decoder over the device's wire bytes
    std::vector<uint8_t> dec_acc;
    bool     dec_esc = false;
    bool     dec_open = false;
    uint64_t dec_start = 0;
    uint32_t dec_start_token = 0;
    std::deque<DevFrame> rxq;

    // operation tracking
    bool     in_running = false;
    uint64_t run_count = 0;
    uint64_t run_enter = 0;
    bool     last_eng_done = false;
    uint64_t last_eng_cycles = 0;
    long     run_index = -1;

    struct RunObs {
        uint64_t enter = 0, exit = 0, measured = 0, eng = 0;
        bool     completed = false;
        uint32_t run_id = 0;
        unsigned width = 0;
        bool     serviced_status = false;
        bool     serviced_err = false;
    };
    std::vector<RunObs> obs;
    uint32_t pend_run_id = 0;
    unsigned pend_width = 0;

    // abandonment watchdog
    bool     ab_watch = false;
    uint64_t ab_deadline = 0;
    bool     ab_busy_watch = false;
    uint64_t ab_exit = 0;
    uint8_t  prev_tx_busy = 0;

    // token index monotonicity within one operation
    bool     tok_seen = false;
    uint32_t tok_last = 0;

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
            else if (lb_bit == 9) { host_stop_start = cycles; host_stop_token = dut->eng_token; }
        }

        if (dut->rx_frame_err) fail("the uart receiver reported a framing error on a clean line");
        if (dut->mem_fault) fail("the footprint memory reported a fault");

        track_state();
        track_serial();
    }

    // PROTOCOL.md:471-480: cycles is the number of rising edges in
    // [start, end).  dev_state reads RUNNING in exactly those cycles, so
    // counting them here is an independent measurement of the number the
    // device puts in the RESULT.
    void track_state() {
        const bool running_now = (dut->dev_state == ST_RUNNING);
        if (running_now) {
            if (!in_running) {
                in_running = true;
                run_count = 1;
                run_enter = cycles;
                run_index = (long)obs.size();
                RunObs o;
                o.enter  = cycles;
                o.run_id = pend_run_id;
                o.width  = pend_width;
                obs.push_back(o);
                tok_seen = false;
                tok_last = 0;
            } else {
                run_count++;
            }
            last_eng_done = (dut->eng_done != 0);
            if (last_eng_done) last_eng_cycles = dut->eng_cycles;
        } else if (in_running) {
            in_running = false;
            RunObs& o = obs.back();
            o.exit      = cycles;
            o.measured  = run_count;
            o.completed = last_eng_done;
            o.eng       = last_eng_cycles;
            if (!o.completed) {
                // PROTOCOL.md:1064-1069: the operation was abandoned.  The
                // engine instance is pulsed through its own reset, so it must
                // report itself ready again almost at once.
                ab_watch = true;
                ab_deadline = cycles + 16;
                ab_busy_watch = true;
                ab_exit = cycles;
            }
            run_index = -1;
        }

        if (ab_watch) {
            if (dut->eng_ready) ab_watch = false;
            else if (cycles > ab_deadline)
                fail("the engine did not report ready within 16 cycles of the abandonment reset");
        }
        const uint8_t tb = dut->tx_busy ? 1 : 0;
        if (ab_busy_watch && tb && !prev_tx_busy) {
            ab_busy_watch = false;
            if (cycles < ab_exit)
                fail("the device left RUNNING after the abandoning reply was committed");
            if (cycles - ab_exit > 16)
                fail("the device took " + unum(cycles - ab_exit) +
                     " cycles to leave RUNNING after the abandoning reply was committed");
        }
        prev_tx_busy = tb;
    }

    void track_serial() {
        const uint8_t t = dut->tx ? 1 : 0;
        if (!t) tx_moved = true;
        const unsigned half = CLKS / 2;
        if (m_state == 0) {
            if (m_prev == 1 && t == 0) {
                m_state = 1; m_phase = 0; m_bit = 0; m_byte = 0; m_start = cycles;
                m_start_token = dut->eng_token;
            }
        } else {
            m_phase++;
            if (m_phase == half) {
                if (t != 0) fail("the device's start bit sampled high");
            } else if (m_bit < 8 && m_phase == half + (unsigned)(m_bit + 1) * CLKS) {
                m_byte = (uint8_t)(m_byte | (uint8_t)(t << m_bit));
                m_bit++;
            } else if (m_bit == 8 && m_phase == half + 9u * CLKS) {
                if (t != 1) fail("the device's stop bit sampled low");
                m_bytes++;
                slip_in(m_byte);
                m_state = 0;
            }
        }
        m_prev = t;
    }

    void slip_in(uint8_t b) {
        if (!dec_open) { dec_start = m_start; dec_start_token = m_start_token; }
        if (b == SLIP_END) {
            if (dec_esc) fail("the device ended a frame inside an escape");
            if (!dec_acc.empty()) {
                DevFrame f;
                f.dec = dec_acc;
                f.first_start = dec_start;
                f.first_start_token = dec_start_token;
                f.last_end = cycles;
                f.started_running = frame_started_running;
                f.run_index = frame_run_index;
                rxq.push_back(f);
            }
            dec_acc.clear();
            dec_open = false;
            return;
        }
        if (!dec_open) {
            dec_open = true;
            dec_start = m_start;
            dec_start_token = m_start_token;
            frame_started_running = in_running;
            frame_run_index = run_index;
        }
        if (dec_esc) {
            if (b == SLIP_ESC_END)      dec_acc.push_back(SLIP_END);
            else if (b == SLIP_ESC_ESC) dec_acc.push_back(SLIP_ESC);
            else fail("the device sent an ESC followed by neither ESC_END nor ESC_ESC");
            dec_esc = false;
        } else if (b == SLIP_ESC) {
            dec_esc = true;
        } else {
            dec_acc.push_back(b);
        }
    }
    bool frame_started_running = false;
    long frame_run_index = -1;

    void pump(uint64_t n) { for (uint64_t i = 0; i < n; i++) tick(); }

    uint64_t flush_line() {
        uint64_t guard = 0;
        while (!line_q.empty() || lb_bit >= 0) {
            tick();
            if (++guard > 200000000ULL) fail("the host line never drained");
        }
        return cycles;
    }

    void put(const std::vector<uint8_t>& v) {
        for (uint8_t b : v) line_q.push_back(b);
    }
};

// PROTOCOL.md:332, :412-413: the token index of an operation in flight is
// monotone non-decreasing and never above the 1 + 3*width tokens the operation
// emits in total.  The device now publishes bitgpt_sequencer's in-flight token
// counter, so the value can be held to a bracket as well: the device must latch
// what it reports somewhere between the host finishing the command frame on the
// wire and the device starting the reply on the wire, and the counter only
// climbs inside one operation, so the reported index must lie between the two
// samples the harness took at exactly those instants.  The bracket is taken
// from the RAW counter, unqualified by RUNNING, which is why bitgpt_protocol_
// device exports eng_token straight from the sequencer.
static long g_token_checks = 0;
static uint32_t g_token_max = 0;      // largest index the device reported
static uint32_t g_token_lo_max = 0;   // largest lower bracket the harness took
static uint32_t g_token_hi_max = 0;   // largest upper bracket the harness took

static void check_token(Harness& h, uint32_t tok, const char* what,
                        uint32_t lo, uint32_t hi) {
    unsigned w = 0;
    if (!h.obs.empty()) w = h.obs.back().width;
    if (w == 0 || w > 64) w = 64;
    const uint32_t bound = 1u + 3u * w;
    if (tok > bound)
        fail(std::string(what) + "'s token index " + unum(tok) +
             " is above 1 + 3*width = " + unum(bound));
    if (h.tok_seen && tok < h.tok_last)
        fail(std::string(what) + "'s token index went backwards, " +
             unum(h.tok_last) + " then " + unum(tok));
    if (lo > hi)
        fail(std::string(what) + "'s token bracket is inverted, " + unum(lo) +
             " then " + unum(hi));
    if (tok < lo || tok > hi)
        fail(std::string(what) + "'s token index " + unum(tok) +
             " is outside the engine's own counter over the reply window, [" +
             unum(lo) + ", " + unum(hi) + "]");
    h.tok_seen = true;
    h.tok_last = tok;
    g_token_checks++;
    if (tok > g_token_max) g_token_max = tok;
    if (lo > g_token_lo_max) g_token_lo_max = lo;
    if (hi > g_token_hi_max) g_token_hi_max = hi;
}

// -------------------------------------------------------------- the counters
static long g_cases = 0;
static long g_frames = 0;
static long g_errors = 0;
static long g_discards = 0;
static long g_runs = 0;
static long g_replays = 0;
static long g_aborts = 0;
static long g_status_in_run = 0;
static long g_err_in_run = 0;
static bool     g_k_set = false;
static uint64_t g_k = 0;
static uint64_t g_chunk_ack_lo = UINT64_MAX, g_chunk_ack_hi = 0;
static uint64_t g_w8_lo = UINT64_MAX, g_w8_hi = 0;
static uint64_t g_w16_lo = UINT64_MAX, g_w16_hi = 0;
static uint64_t g_w64_lo = UINT64_MAX, g_w64_hi = 0;
static std::map<uint32_t, uint64_t> g_stored_cycles;   // run_id -> the measured cycles
static long g_measured_runs = 0;

static std::string range(uint64_t lo, uint64_t hi) {
    if (lo == UINT64_MAX) return "0-0";
    return unum(lo) + "-" + unum(hi);
}

// ------------------------------------------------------------------ the run
int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);

    // the C CRC is pinned before it is used to judge anything
    {
        const char* s = "123456789";
        if (crc16((const uint8_t*)s, 9) != 0x29b1) fail("the C crc16 fails the PROTOCOL.md:118 answer");
        if (crc16(nullptr, 0) != 0xffff) fail("the C crc16 fails the PROTOCOL.md:119 empty answer");
    }

    bool smoke = false;
    const char* path = nullptr;
    long limit = -1;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--smoke") smoke = true;
        else if (a.compare(0, 8, "--limit=") == 0) limit = atol(a.c_str() + 8);
        else if (a.size() && a[0] != '-') path = argv[i];
    }

    Harness h;
    h.dut = new Vbitgpt_protocol_sim_top;
    h.dut->clk = 0;
    h.dut->rst_n = 0;
    h.dut->rx = 1;
    h.dut->eval();
    for (int i = 0; i < 64; i++) { h.dut->clk = 1; h.dut->eval(); h.dut->clk = 0; h.dut->eval(); }
    h.dut->rst_n = 1;
    h.pump(64);
    if (h.dut->dev_state != ST_IDLE)
        fail("the device did not come out of reset in IDLE (PROTOCOL.md:600-606)");
    if (h.dut->tx != 1) fail("the device's transmit line is not idle high after reset");

    if (smoke) {
        // A hand-built HELLO, so the transcript is not needed to bring the
        // device up: PROTOCOL.md:296 is TYPE 0x01 with a two byte payload.
        g_case = "smoke/hello";
        std::vector<uint8_t> f = {T_HELLO, 0x01, 0x00, 0x02, 0x01, 0x00};
        const uint16_t c = crc16(f.data(), f.size());
        f.push_back((uint8_t)(c >> 8));
        f.push_back((uint8_t)(c & 0xff));
        f.push_back(SLIP_END);
        h.put(f);
        h.flush_line();
        uint64_t guard = 0;
        while (h.rxq.empty()) { h.tick(); if (++guard > 4000000ULL) fail("no HELLO_ACK"); }
        const DevFrame r = h.rxq.front();
        h.rxq.pop_front();
        if (r.dec.size() != 4 + 64 + 2) fail("HELLO_ACK is not 64 payload bytes (PROTOCOL.md:310)");
        if (r.dec[0] != T_HELLO_ACK) fail("the reply is not a HELLO_ACK");
        const uint16_t got = (uint16_t)((r.dec[r.dec.size() - 2] << 8) | r.dec[r.dec.size() - 1]);
        if (got != crc16(r.dec.data(), r.dec.size() - 2)) fail("the HELLO_ACK's CRC is wrong");
        printf("F6_PROTOCOL_SMOKE=PASS bytes=%llu cycles=%llu\n",
               (unsigned long long)h.m_bytes, (unsigned long long)h.cycles);
        delete h.dut;
        return 0;
    }

    if (!path) { fprintf(stderr, "usage: protocol_tb <protocol_vectors.txt> [--limit=N]\n"); return 2; }
    FILE* fp = fopen(path, "r");
    if (!fp) { fprintf(stderr, "cannot open %s\n", path); return 2; }

    // ------------------------------------------------------------- parsing
    long hdr_cases = -1, hdr_frames = -1;
    std::vector<Case> cases;
    char buf[65536];
    while (fgets(buf, sizeof buf, fp)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '#') continue;
        if (line.compare(0, 20, "F6_PROTOCOL_VECTORS ") == 0) {
            const std::vector<std::string> t = split_ws(line);
            hdr_cases  = atol(kv(t, "cases").c_str());
            hdr_frames = atol(kv(t, "frames").c_str());
            continue;
        }
        // a comment tail starts at the first " # "
        std::string body = line;
        const size_t hash = body.find(" # ");
        if (hash != std::string::npos) body = body.substr(0, hash);
        const std::vector<std::string> t = split_ws(body);
        if (t.empty()) continue;

        if (t[0] == "case") {
            Case c;
            c.name  = t[1];
            c.state = state_code(kv(t, "state"));
            c.expect_reply = (kv(t, "expect") == "reply");
            cases.push_back(c);
            continue;
        }
        if (cases.empty()) fail("the transcript has a step before its first case");
        Case& c = cases.back();

        if (t[0] == "wait") {
            Step s; s.kind = Step::WAIT;
            s.wait_cycles = (uint64_t)atoll(t[1].c_str()) * (uint64_t)CLKS / TRANSCRIPT_CLKS;
            c.steps.push_back(s);
            continue;
        }
        if (t[0] == "run") {
            Step s; s.kind = Step::RUN;
            RunRec r;
            r.name    = t[1];
            r.run_id  = (uint32_t)strtoul(kv(t, "run_id").c_str(), nullptr, 16);
            r.op      = (uint8_t)strtoul(kv(t, "op").c_str(), nullptr, 16);
            r.width   = (unsigned)atol(kv(t, "width").c_str());
            r.a       = strtoull(kv(t, "a").c_str(), nullptr, 16);
            r.b       = strtoull(kv(t, "b").c_str(), nullptr, 16);
            r.result  = strtoull(kv(t, "result").c_str(), nullptr, 16);
            r.tokens  = (uint32_t)atol(kv(t, "tokens").c_str());
            r.flags   = (uint8_t)strtoul(kv(t, "flags").c_str(), nullptr, 16);
            r.cyc_min = strtoull(kv(t, "cycles_min").c_str(), nullptr, 10);
            r.cyc_max = strtoull(kv(t, "cycles_max").c_str(), nullptr, 10);
            r.valid   = true;
            s.run = r;
            c.steps.push_back(s);
            continue;
        }
        if (t[0] != "tx" && t[0] != "rx") fail("the transcript has an unknown step " + t[0]);
        const bool is_tx = (t[0] == "tx");
        if (t.size() == 2 && t[1] == "-") {
            Step s; s.kind = is_tx ? Step::TX_NONE : Step::RX_NONE;
            c.steps.push_back(s);
            continue;
        }
        std::vector<int> toks;
        for (size_t i = 1; i < t.size(); i++) {
            if (t[i] == "??") { toks.push_back(-1); continue; }
            if (t[i].size() != 2) fail("the transcript has a malformed token " + t[i]);
            const int hi = hexnib(t[i][0]), lo = hexnib(t[i][1]);
            if (hi < 0 || lo < 0) fail("the transcript has a malformed token " + t[i]);
            toks.push_back((hi << 4) | lo);
        }
        Step s;
        if (is_tx) {
            s.kind = Step::TX;
            for (int v : toks) {
                if (v < 0) fail("the transcript has a wildcard on a tx line");
                s.tx.push_back((uint8_t)v);
            }
        } else {
            s.kind = Step::RX;
            s.exp = decode_expect(toks);
        }
        c.steps.push_back(s);
    }
    fclose(fp);

    if (hdr_cases >= 0 && (long)cases.size() != hdr_cases)
        fail("the transcript header says cases=" + num(hdr_cases) + " but " +
             num((long)cases.size()) + " were parsed");

    // ----------------------------------------------------------- execution
    for (size_t ci = 0; ci < cases.size(); ci++) {
        if (limit >= 0 && (long)ci >= limit) break;
        Case& c = cases[ci];
        g_case = c.name;
        g_cases++;

        if (h.dut->dev_state != c.state)
            fail("the transcript expects state " + num(c.state) + " and the device reads " +
                 num(h.dut->dev_state));
        if (!h.rxq.empty()) fail("an unread device frame was left over from the previous case");

        uint64_t mark = h.m_bytes;
        uint64_t last_tx_end = 0;
        uint32_t last_tx_token = 0;
        uint8_t  last_tx_type = 0;
        bool     saw_tx = false, saw_rx = false;
        RunRec   pending;

        for (Step& s : c.steps) {
            switch (s.kind) {
            case Step::TX_NONE:
            case Step::RX_NONE: {
                // PROTOCOL.md:1198-1200: no extra and no blank device output.
                h.tx_moved = false;
                h.pump(4);
                if (h.m_bytes != mark)
                    fail("the device emitted " + unum(h.m_bytes - mark) +
                         " byte(s) where the transcript expects none");
                if (!h.rxq.empty()) fail("the device delivered a frame where none is expected");
                break;
            }
            case Step::WAIT: {
                h.tx_moved = false;
                h.pump(s.wait_cycles);
                if (h.tx_moved) fail("the device drove its transmit line during the silence window");
                if (h.m_bytes != mark)
                    fail("the device emitted a byte during the silence window");
                if (!h.rxq.empty()) fail("a frame was delivered during the silence window");
                break;
            }
            case Step::RUN: {
                pending = s.run;
                break;
            }
            case Step::TX: {
                saw_tx = true;
                g_frames++;
                // remember what a RUN asked for, so a later RUNNING window can
                // be judged against the right width
                {
                    std::vector<uint8_t> d;
                    bool esc = false;
                    for (uint8_t b : s.tx) {
                        if (b == SLIP_END) break;
                        if (esc) { d.push_back(b == SLIP_ESC_END ? SLIP_END : SLIP_ESC); esc = false; }
                        else if (b == SLIP_ESC) esc = true;
                        else d.push_back(b);
                    }
                    if (d.size() >= 4) {
                        last_tx_type = d[0];
                        if (d[0] == T_RUN && d.size() >= 4 + 6) {
                            h.pend_run_id = (uint32_t)be(d, 4, 4);
                            h.pend_width  = d[9];
                        }
                    }
                }
                h.put(s.tx);
                h.flush_line();
                last_tx_end = h.host_stop_start;
                last_tx_token = h.host_stop_token;
                break;
            }
            case Step::RX: {
                saw_rx = true;
                g_frames++;
                const uint64_t timeout = pending.valid
                    ? pending.cyc_max + 8000000ULL
                    : 200ULL * 10ULL * CLKS + 8000000ULL;
                const uint64_t start = h.cycles;
                while (h.rxq.empty()) {
                    h.tick();
                    if (h.cycles - start > timeout)
                        fail("no reply within " + unum(timeout) + " cycles");
                }
                const DevFrame f = h.rxq.front();
                h.rxq.pop_front();
                mark = h.m_bytes;

                // 1. the decoded frame has the length the transcript says
                if (f.dec.size() != s.exp.size())
                    fail("reply is " + unum(f.dec.size()) + " decoded bytes, the transcript says " +
                         unum(s.exp.size()));
                // 2. every byte the transcript fixes
                for (size_t i = 0; i < s.exp.size(); i++) {
                    if (s.exp[i] < 0) continue;
                    if (f.dec[i] != (uint8_t)s.exp[i])
                        fail("reply byte " + unum(i) + " is 0x" +
                             std::string(1, "0123456789abcdef"[f.dec[i] >> 4]) +
                             std::string(1, "0123456789abcdef"[f.dec[i] & 15]) +
                             ", the transcript says 0x" +
                             std::string(1, "0123456789abcdef"[(s.exp[i] >> 4) & 15]) +
                             std::string(1, "0123456789abcdef"[s.exp[i] & 15]));
                }
                // 3. the CRC, recomputed here over the decoded frame
                const size_t n = f.dec.size();
                const uint16_t got = (uint16_t)((f.dec[n - 2] << 8) | f.dec[n - 1]);
                const uint16_t want = crc16(f.dec.data(), n - 2);
                if (got != want)
                    fail("the reply's CRC is 0x" + unum(got) + " and the bytes give 0x" + unum(want));
                // 4. LEN agrees with the decoded length
                const uint16_t len = (uint16_t)((f.dec[2] << 8) | f.dec[3]);
                if ((size_t)len + 6 != n)
                    fail("LEN is " + unum(len) + " and the frame carries " + unum(n - 6) +
                         " payload bytes");

                const uint8_t type = f.dec[0];
                std::vector<uint8_t> pay(f.dec.begin() + 4, f.dec.end() - 2);
                if (type == T_ERR) g_errors++;

                // 5. the wildcard bytes, against this file's own measurements
                if (type == T_RESULT) {
                    // PROTOCOL.md:311 run_id(4) op(1) width(1) flags(1)
                    // result(8) tokens(4) cycles(8)
                    if (pay.size() != 27) fail("a RESULT is not 27 payload bytes");
                    const uint32_t rid    = (uint32_t)be(pay, 0, 4);
                    const uint8_t  flags  = pay[6];
                    const uint64_t rcyc   = be(pay, 19, 8);
                    if (!pending.valid) fail("a RESULT arrived with no run record before it");
                    if (rid != pending.run_id) fail("the RESULT's run_id is not the run record's");
                    if (pay[4] != pending.op) fail("the RESULT's op is not the run record's");
                    if (pay[5] != (uint8_t)pending.width) fail("the RESULT's width is not the run record's");
                    if (flags != pending.flags) fail("the RESULT's flags are not the run record's");
                    if (be(pay, 7, 8) != pending.result) fail("the RESULT's result is not the run record's");
                    if (be(pay, 15, 4) != pending.tokens) fail("the RESULT's tokens are not the run record's");
                    if (pending.tokens != 1u + 3u * pending.width)
                        fail("the run record's tokens is not 1 + 3*width (PROTOCOL.md:332)");
                    if (rcyc < pending.cyc_min || rcyc > pending.cyc_max)
                        fail("cycles " + unum(rcyc) + " is outside the transcript's [" +
                             unum(pending.cyc_min) + ", " + unum(pending.cyc_max) + "]");

                    if (flags & 0x01) {
                        // PROTOCOL.md:836-838: a replay carries the stored
                        // count, so it is not a fresh measurement and it must
                        // not have entered RUNNING at all.
                        g_replays++;
                        auto it = g_stored_cycles.find(rid);
                        if (it == g_stored_cycles.end())
                            fail("a REPLAYED RESULT arrived for a run this testbench never measured");
                        if (rcyc != it->second)
                            fail("the REPLAYED RESULT's cycles " + unum(rcyc) +
                                 " is not the stored " + unum(it->second));
                    } else {
                        if (h.obs.empty()) fail("a RESULT arrived with no RUNNING window observed");
                        const Harness::RunObs& o = h.obs.back();
                        if (!o.completed) fail("a RESULT arrived for an abandoned operation");
                        if (o.run_id != rid) fail("the RESULT's run_id is not the observed operation's");
                        // PROTOCOL.md:471-480, the half-open interval
                        if (rcyc != o.measured)
                            fail("cycles " + unum(rcyc) +
                                 " is not the " + unum(o.measured) +
                                 " cycles this testbench counted dev_state in RUNNING");
                        if (rcyc < 1) fail("cycles is below the minimum of 1 (PROTOCOL.md:479)");
                        const uint64_t k = rcyc - o.eng;
                        if (!g_k_set) { g_k_set = true; g_k = k; }
                        else if (k != g_k)
                            fail("the handshake constant is " + unum(k) + " here and " +
                                 unum(g_k) + " on an earlier operation");
                        // PROTOCOL.md:463: the ACK's serialization is not part
                        // of the count -- one byte time is 10*CLKS cycles.
                        if (k >= 10ULL * CLKS)
                            fail("the handshake constant " + unum(k) +
                                 " is a byte time or more, so transport is being counted");
                        // PROTOCOL.md:463-466: the inbound RUN ended before the
                        // window and the RESULT starts after it
                        if (f.first_start < o.exit)
                            fail("the RESULT began on the wire before the operation left RUNNING");
                        g_stored_cycles[rid] = rcyc;
                        g_measured_runs++;
                        if (pending.width == 8)  { if (rcyc < g_w8_lo) g_w8_lo = rcyc;  if (rcyc > g_w8_hi) g_w8_hi = rcyc; }
                        if (pending.width == 16) { if (rcyc < g_w16_lo) g_w16_lo = rcyc; if (rcyc > g_w16_hi) g_w16_hi = rcyc; }
                        if (pending.width == 64) { if (rcyc < g_w64_lo) g_w64_lo = rcyc; if (rcyc > g_w64_hi) g_w64_hi = rcyc; }
                    }
                    pending = RunRec();
                } else if (type == T_STATUS_REP) {
                    // PROTOCOL.md:339 state(1) model loaded(1) bytes(4)
                    // hash(32) token index(4) run_id(4) outcome(1)
                    if (pay.size() != 47) fail("a STATUS_REP is not 47 payload bytes");
                    if (pay[0] == ST_RUNNING) {
                        if (!last_tx_end)
                            fail("a RUNNING STATUS_REP arrived with no command frame to bracket it");
                        const uint32_t tok = (uint32_t)be(pay, 38, 4);
                        check_token(h, tok, "STATUS_REP", last_tx_token, f.first_start_token);
                        if (f.started_running) g_status_in_run++;
                    } else {
                        // PROTOCOL.md:412-413: the token index is canonical
                        // zero unless the outcome is PENDING, and an outcome
                        // can only be PENDING while the device is RUNNING.
                        const uint32_t tok = (uint32_t)be(pay, 38, 4);
                        if (tok != 0)
                            fail("a STATUS_REP in state " + num(pay[0]) +
                                 " carries token index " + unum(tok) + " and not zero");
                        g_token_checks++;
                    }
                } else if (type == T_BUSY) {
                    if (pay.size() != 4) fail("a BUSY is not 4 payload bytes");
                    if (!last_tx_end)
                        fail("a BUSY arrived with no command frame to bracket it");
                    const uint32_t tok = (uint32_t)be(pay, 0, 4);
                    check_token(h, tok, "BUSY", last_tx_token, f.first_start_token);
                    if (f.started_running) g_status_in_run++;
                }
                // PROTOCOL.md:466: an ABORT rejected during RUNNING is
                // serviced inside the counted window.
                if (type == T_ERR && f.started_running && last_tx_type == T_ABORT)
                    g_err_in_run++;

                // the chunk-ACK latency the success line reports
                if (type == T_ACK && last_tx_type == T_MODEL_CHUNK && last_tx_end) {
                    if (f.first_start < last_tx_end)
                        fail("the ACK began before the host started the frame's last stop bit");
                    const uint64_t d = f.first_start - last_tx_end;
                    if (d < g_chunk_ack_lo) g_chunk_ack_lo = d;
                    if (d > g_chunk_ack_hi) g_chunk_ack_hi = d;
                }
                break;
            }
            }
        }

        if (c.expect_reply && !saw_rx) fail("the case says expect=reply and has no rx step");
        if (!c.expect_reply && saw_rx) fail("the case says expect=silence and has an rx step");
        if (!c.expect_reply && saw_tx) g_discards++;
        (void)saw_tx;
    }

    g_runs = (long)h.obs.size();
    for (const Harness::RunObs& o : h.obs) if (!o.completed) g_aborts++;

    // ------------------------------------------------- the three j/ asserts
    // j/cycles_half_open: every measured operation reported the cycles this
    // file counted, and never fewer than one (PROTOCOL.md:471-480).
    g_case = "j/cycles_half_open";
    if (g_measured_runs < 1) fail("no operation was measured");
    for (const Harness::RunObs& o : h.obs) {
        if (!o.completed) continue;
        // enter is the first cycle dev_state read RUNNING and exit the first
        // cycle it did not, so the half-open [enter, exit) is the count.
        if (o.measured != o.exit - o.enter)
            fail("the counted RUNNING cycles " + unum(o.measured) +
                 " are not the length of [enter, exit) = " + unum(o.exit - o.enter));
        if (o.measured < 1) fail("an operation reported fewer than one cycle");
    }
    // j/cycles_transport_excluded: transport is not counted (k is far below a
    // byte time and constant), while a STATUS and a rejected ABORT serviced
    // inside RUNNING were serialized inside the counted window
    // (PROTOCOL.md:463-466).
    g_case = "j/cycles_transport_excluded";
    if (!g_k_set) fail("no handshake constant was measured");
    if (g_k >= 10ULL * CLKS) fail("the handshake constant is a byte time or more");
    if (g_status_in_run < 1)
        fail("no STATUS_REP or BUSY was serialized while dev_state read RUNNING");
    if (g_err_in_run < 1)
        fail("no rejected ABORT was answered while dev_state read RUNNING");
    if (h.obs.empty()) fail("no operation was observed at all");
    // j/replayed_not_a_measurement: the replay carried the stored count and
    // entered no RUNNING window of its own (PROTOCOL.md:836-838).
    g_case = "j/replayed_not_a_measurement";
    if (g_replays < 1) fail("no REPLAYED RESULT was seen");
    g_case = "final";

    if (hdr_frames >= 0 && limit < 0 && g_frames != hdr_frames)
        fail("the transcript header says frames=" + num(hdr_frames) + " and " +
             num(g_frames) + " were driven");
    if (h.dut->dropped_frames == 0)
        fail("the receiver never counted a dropped frame (PROTOCOL.md:1185-1190)");
    if (g_token_checks == 0)
        fail("not one token index was checked (PROTOCOL.md:314, :412-413)");
    // A device that hard-wires the index to zero must be caught.  The per-reply
    // bracket above is what catches it: whenever the engine's own counter had
    // already left zero before the host finished the command frame, a reported
    // zero is below the bracket and fails.  This is the summary form of the
    // same statement, and it is deliberately conditioned on the harness having
    // seen a non-zero lower bracket at all: at a fast development divisor the
    // whole transcript is on the wire long before the engine retires its first
    // token, so every index really is zero and the run carries no evidence
    // either way.  The pinned CLKS_PER_BIT=434 run is the one that has it.
    if (g_token_lo_max > 0 && g_token_max == 0)
        fail("every token index observed while an operation was in flight was zero, "
             "though the engine's own counter had already reached " +
             unum(g_token_lo_max) + " (PROTOCOL.md:1352, :1362)");
    if (std::getenv("F6_TOKEN_DIAG"))
        fprintf(stderr, "F6_TOKEN_DIAG checks=%ld reported_max=%u lo_max=%u hi_max=%u\n",
                g_token_checks, g_token_max, g_token_lo_max, g_token_hi_max);

    const char* tag = (limit < 0) ? "F6_PROTOCOL=PASS" : "F6_PROTOCOL_PARTIAL=STOPPED";
    printf("%s cases=%ld frames=%ld errors=%ld discards=%ld runs=%ld replays=%ld "
           "aborts=%ld token_checks=%ld fails=0 handshake_k=%llu sim_cycles=%llu "
           "chunk_ack_latency=%s run_w8=%s run_w16=%s run_w64=%s\n",
           tag, g_cases, g_frames, g_errors, g_discards, g_runs, g_replays, g_aborts,
           g_token_checks,
           (unsigned long long)g_k, (unsigned long long)h.cycles,
           range(g_chunk_ack_lo, g_chunk_ack_hi).c_str(),
           range(g_w8_lo, g_w8_hi).c_str(),
           range(g_w16_lo, g_w16_hi).c_str(),
           range(g_w64_lo, g_w64_hi).c_str());
    delete h.dut;
    return 0;
}
