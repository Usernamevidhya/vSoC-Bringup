// =============================================================================
// sim/main.cpp -- standalone Verilator verification of vsoc_dma_accel
//
//   ./vsoc_sim                 run all tests
//   ./vsoc_sim <name>...       run selected tests
//   ./vsoc_sim --list          list test names
//   ./vsoc_sim --no-vcd ...    skip waveform dumping
//
// Every test starts from power-on reset with its own VCD in waveforms/.
// Output protocol (parsed by tests/rtl/test_rtl.py):
//   TEST <name> PASS|FAIL cycles=<n>
//   SUMMARY <passed>/<total>
// Reference CRC comes from zlib's crc32(), not from this project's code.
// =============================================================================
#include <zlib.h>

#include <cinttypes>
#include <cstdarg>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "vsoc_model.h"
#include "vsoc_regs.h"

static bool g_vcd = true;

// ----------------------------------------------------------------------------
// Sparse 64-bit memory with error windows and configurable latency
// ----------------------------------------------------------------------------
struct Memory {
    std::unordered_map<uint64_t, uint32_t> words;
    std::vector<std::pair<uint64_t, uint64_t>> err;   // [lo, hi) -> bus error

    bool is_err(uint64_t a) const
    {
        for (auto &r : err)
            if (a >= r.first && a < r.second) return true;
        return false;
    }
    void w32(uint64_t a, uint32_t v) { words[a & ~3ull] = v; }
    uint32_t r32(uint64_t a) const
    {
        auto it = words.find(a & ~3ull);
        return it == words.end() ? 0u : it->second;
    }
    void wbuf(uint64_t a, const std::vector<uint8_t> &b)
    {
        for (size_t i = 0; i < b.size(); i += 4) {
            uint32_t v = 0;
            for (size_t k = 0; k < 4 && i + k < b.size(); k++) v |= uint32_t(b[i + k]) << (8 * k);
            w32(a + i, v);
        }
    }
    std::vector<uint8_t> rbuf(uint64_t a, size_t n) const
    {
        std::vector<uint8_t> b(n);
        for (size_t i = 0; i < n; i++) b[i] = uint8_t(r32(a + i) >> (8 * ((a + i) & 3)));
        return b;
    }
};

// ----------------------------------------------------------------------------
// Test bench: model + memory + checks
// ----------------------------------------------------------------------------
class Bench {
public:
    Bench(const std::string &name, uint32_t seed)
        : m(g_vcd ? "waveforms/" + name + ".vcd" : ""), rng(seed)
    {
        m.post_tick = [this] { service(); };
        m.reset();
    }

    VsocModel m;
    Memory mem;
    std::mt19937 rng;
    int min_lat = 0, max_lat = 3;
    std::vector<std::string> fails;

    // memory service called after every edge
    void service()
    {
        if (m.has_req()) {
            cur_      = m.take_req();
            have_cur_ = true;
            lat_left_ = min_lat + (max_lat > min_lat ? int(rng() % unsigned(max_lat - min_lat + 1)) : 0);
        }
        if (have_cur_ && !m.rsp_pending()) {
            if (lat_left_ > 0) { lat_left_--; return; }
            uint32_t d = 0;
            bool e = mem.is_err(cur_.addr);
            if (!e) {
                if (cur_.write) mem.w32(cur_.addr, cur_.wdata);
                else            d = mem.r32(cur_.addr);
            }
            m.give_rsp(d, e);
            have_cur_ = false;
        }
    }

    void check(bool c, const char *fmt, ...)
    {
        if (c) return;
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        fails.emplace_back(buf);
        printf("    FAIL @%" PRIu64 ": %s\n", m.cycle(), buf);
    }
    void eq(uint32_t got, uint32_t exp, const char *what)
    {
        check(got == exp, "%s: got 0x%08x expected 0x%08x", what, got, exp);
    }

    uint32_t rd(uint32_t o) { return m.csr_read(o); }
    void     wr(uint32_t o, uint32_t v) { m.csr_write(o, v); }
    void     step(int n) { for (int i = 0; i < n; i++) m.tick(); }

    // poll a register until (reg & mask) == val; returns cycles spent or -1
    long wait_reg(uint32_t off, uint32_t mask, uint32_t val, long max_cycles)
    {
        uint64_t t0 = m.cycle();
        while (m.cycle() - t0 < uint64_t(max_cycles)) {
            if ((rd(off) & mask) == val) return long(m.cycle() - t0);
        }
        return -1;
    }

    // canonical bring-up sequence (what the Linux driver does in probe)
    bool bringup()
    {
        wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN);
        if (wait_reg(VSOC_REG_CLK_RST, VSOC_CLKRST_PLL_LOCK, VSOC_CLKRST_PLL_LOCK, 200) < 0) {
            check(false, "PLL_LOCK never set");
            return false;
        }
        wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST);
        if (wait_reg(VSOC_REG_CLK_RST, VSOC_CLKRST_RST_DONE, VSOC_CLKRST_RST_DONE, 200) < 0) {
            check(false, "RST_DONE never set");
            return false;
        }
        return true;
    }

    void ring_setup(uint64_t base, uint32_t len, uint32_t irq_mask = 0)
    {
        wr(VSOC_REG_CTRL, 0);
        wr(VSOC_REG_RING_BASE_LO, uint32_t(base));
        wr(VSOC_REG_RING_BASE_HI, uint32_t(base >> 32));
        wr(VSOC_REG_RING_LEN, len);
        wr(VSOC_REG_IRQ_MASK, irq_mask);
        ring_base_ = base;
        ring_len_  = len;
        tail_      = 0;
    }
    void run(uint32_t extra = 0) { wr(VSOC_REG_CTRL, VSOC_CTRL_RUN | extra); }

    void put_desc(uint32_t idx, uint64_t src, uint64_t dst, uint32_t len, uint32_t flags)
    {
        uint64_t d = ring_base_ + uint64_t(idx) * VSOC_DESC_SIZE;
        mem.w32(d + VSOC_DESC_SRC_LO, uint32_t(src));
        mem.w32(d + VSOC_DESC_SRC_HI, uint32_t(src >> 32));
        mem.w32(d + VSOC_DESC_DST_LO, uint32_t(dst));
        mem.w32(d + VSOC_DESC_DST_HI, uint32_t(dst >> 32));
        mem.w32(d + VSOC_DESC_LEN, len);
        mem.w32(d + VSOC_DESC_CRC, 0);
        mem.w32(d + 0x1C, 0);
        mem.w32(d + VSOC_DESC_FLAGS, flags);
    }
    uint32_t desc_word(uint32_t idx, uint32_t off) { return mem.r32(ring_base_ + uint64_t(idx) * VSOC_DESC_SIZE + off); }

    // submit one descriptor at the current tail and ring the doorbell
    uint32_t submit(uint64_t src, uint64_t dst, uint32_t len, uint32_t flags = VSOC_DFLAG_OWN | VSOC_DFLAG_IOC)
    {
        uint32_t idx = tail_;
        put_desc(idx, src, dst, len, flags);
        tail_ = (tail_ + 1) % ring_len_;
        wr(VSOC_REG_TAIL_PTR, tail_);
        return idx;
    }
    bool wait_head(uint32_t h, long max_cycles = 200000)
    {
        long c = wait_reg(VSOC_REG_HEAD_PTR, 0xFFFFFFFF, h, max_cycles);
        check(c >= 0, "HEAD never reached %u (HEAD=%u STATUS=0x%08x)", h, rd(VSOC_REG_HEAD_PTR), rd(VSOC_REG_STATUS));
        return c >= 0;
    }
    bool wait_idle(long max_cycles = 200000)
    {
        long c = wait_reg(VSOC_REG_STATUS, VSOC_STATUS_IDLE, VSOC_STATUS_IDLE, max_cycles);
        check(c >= 0, "engine never went idle");
        return c >= 0;
    }

    std::vector<uint8_t> rand_bytes(size_t n)
    {
        std::vector<uint8_t> b(n);
        for (auto &x : b) x = uint8_t(rng());
        return b;
    }
    static uint32_t zcrc(const std::vector<uint8_t> &b)
    {
        return uint32_t(crc32(0L, b.data(), uInt(b.size())));
    }

    uint32_t tail() const { return tail_; }
    void     set_tail(uint32_t t) { tail_ = t; }

private:
    MemReq   cur_{};
    bool     have_cur_ = false;
    int      lat_left_ = 0;
    uint64_t ring_base_ = 0;
    uint32_t ring_len_ = 2;
    uint32_t tail_ = 0;
};

static constexpr uint64_t RING = 0x1000;
static constexpr uint64_t SRC  = 0x10000;
static constexpr uint64_t DST  = 0x40000;

// copy test helper: returns true if data, CRC field and flags are right
static bool check_copy(Bench &b, uint32_t idx, uint64_t src, uint64_t dst, const std::vector<uint8_t> &data,
                       uint32_t crc_xor = 0)
{
    size_t nf = b.fails.size();
    auto got = b.mem.rbuf(dst, data.size());
    b.check(got == data, "desc %u: destination data mismatch", idx);
    b.check(b.mem.rbuf(src, data.size()) == data, "desc %u: source modified", idx);
    b.eq(b.desc_word(idx, VSOC_DESC_CRC), Bench::zcrc(data) ^ crc_xor, "descriptor crc");
    uint32_t f = b.desc_word(idx, VSOC_DESC_FLAGS);
    b.check((f & VSOC_DFLAG_OWN) == 0, "desc %u: OWN not cleared (flags 0x%x)", idx, f);
    b.check((f & VSOC_DFLAG_DONE) != 0, "desc %u: DONE not set (flags 0x%x)", idx, f);
    b.eq(VSOC_DFLAG_ERR(f), 0, "descriptor error code");
    return b.fails.size() == nf;
}

// ============================================================================
// Tests
// ============================================================================
static void t_reset_values(Bench &b)
{
    b.eq(b.rd(VSOC_REG_ID_VER), VSOC_ID_VER_VALUE, "ID_VER");
    b.eq(b.rd(VSOC_REG_CLK_RST), 0, "CLK_RST");
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), 0, "IRQ_STATUS");
    b.eq(b.rd(VSOC_REG_IRQ_MASK), VSOC_IRQ_ALL, "IRQ_MASK (all masked)");
    b.eq(b.rd(VSOC_REG_FAULT_INJ), 0, "FAULT_INJ");
    b.eq(b.rd(VSOC_REG_SCRATCH), 0, "SCRATCH");
    b.eq(b.rd(0x100), 0, "unmapped 0x100");
    b.eq(b.rd(0xFFC), 0, "unmapped 0xFFC");
    b.check(!b.m.busy(), "busy after reset");
    b.check(!b.m.irq_level(), "irq_level after reset");
    // engine domain is not ready until clock + reset sequence
    b.eq(b.rd(VSOC_REG_STATUS), 0xFFFFFFFF, "STATUS before bring-up (gated)");
    b.bringup();
    b.eq(b.rd(VSOC_REG_CLK_RST), VSOC_CLKRST_CLK_EN | VSOC_CLKRST_PLL_LOCK | VSOC_CLKRST_RST_DONE | VSOC_CLKRST_GATED,
         "CLK_RST after bring-up (GATED sticky from earlier read)");
    const uint32_t eng[][2] = {{VSOC_REG_CTRL, 0},          {VSOC_REG_STATUS, VSOC_STATUS_IDLE},
                               {VSOC_REG_RING_BASE_LO, 0},  {VSOC_REG_RING_BASE_HI, 0},
                               {VSOC_REG_RING_LEN, 0},      {VSOC_REG_TAIL_PTR, 0},
                               {VSOC_REG_HEAD_PTR, 0},      {VSOC_REG_CRC_RESULT, 0},
                               {VSOC_REG_DONE_COUNT, 0}};
    for (auto &r : eng) {
        char n[32];
        snprintf(n, sizeof n, "ENG reg 0x%02x", r[0]);
        b.eq(b.rd(r[0]), r[1], n);
    }
}

static void t_csr_rw(Bench &b)
{
    const uint32_t pats[] = {0, 0xFFFFFFFF, 0xA5A5A5A5, 0x5A5A5A5A, 0x12345678};
    for (uint32_t p : pats) { b.wr(VSOC_REG_SCRATCH, p); b.eq(b.rd(VSOC_REG_SCRATCH), p, "SCRATCH pattern"); }
    for (int i = 0; i < 32; i++) { b.wr(VSOC_REG_SCRATCH, 1u << i); b.eq(b.rd(VSOC_REG_SCRATCH), 1u << i, "SCRATCH walking 1"); }
    b.wr(VSOC_REG_IRQ_MASK, 0xFFFFFFFF); b.eq(b.rd(VSOC_REG_IRQ_MASK), 7, "IRQ_MASK width");
    b.wr(VSOC_REG_IRQ_MASK, 5);          b.eq(b.rd(VSOC_REG_IRQ_MASK), 5, "IRQ_MASK value");
    b.wr(VSOC_REG_FAULT_INJ, 0xFFFFFFFF); b.eq(b.rd(VSOC_REG_FAULT_INJ), VSOC_FI_WRITABLE_MASK, "FAULT_INJ writable bits");
    b.wr(VSOC_REG_FAULT_INJ, 0);
    b.wr(VSOC_REG_ID_VER, 0);            b.eq(b.rd(VSOC_REG_ID_VER), VSOC_ID_VER_VALUE, "ID_VER read-only");
    b.wr(VSOC_REG_SCRATCH, 0x11111111);
    b.m.csr_write(VSOC_REG_SCRATCH + 1, 0x22222222);   // unaligned: ignored
    b.eq(b.rd(VSOC_REG_SCRATCH), 0x11111111, "unaligned write ignored");
    b.bringup();
    b.wr(VSOC_REG_CTRL, 0x00100002);     b.eq(b.rd(VSOC_REG_CTRL), 0x00100002, "CTRL wdog fields");
    b.wr(VSOC_REG_CTRL, 0);
    b.wr(VSOC_REG_RING_BASE_LO, 0x1234567F); b.eq(b.rd(VSOC_REG_RING_BASE_LO), 0x12345660, "RING_BASE_LO alignment mask");
    b.wr(VSOC_REG_RING_BASE_HI, 0xDEADBEEF); b.eq(b.rd(VSOC_REG_RING_BASE_HI), 0xDEADBEEF, "RING_BASE_HI");
    b.wr(VSOC_REG_RING_LEN, 8);          b.eq(b.rd(VSOC_REG_RING_LEN), 8, "RING_LEN");
    b.wr(VSOC_REG_TAIL_PTR, 5);          b.eq(b.rd(VSOC_REG_TAIL_PTR), 5, "TAIL_PTR");
    b.wr(VSOC_REG_TAIL_PTR, 13);         b.eq(b.rd(VSOC_REG_TAIL_PTR), 5, "TAIL_PTR wraps with ring mask");
    b.wr(VSOC_REG_HEAD_PTR, 3);          b.eq(b.rd(VSOC_REG_HEAD_PTR), 0, "HEAD_PTR read-only");
    b.wr(VSOC_REG_STATUS, 0);            b.eq(b.rd(VSOC_REG_STATUS), VSOC_STATUS_IDLE, "STATUS read-only");
    b.wr(VSOC_REG_DONE_COUNT, 9);        b.eq(b.rd(VSOC_REG_DONE_COUNT), 0, "DONE_COUNT read-only");
}

static void t_clock_reset_seq(Bench &b)
{
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN);
    b.eq(b.rd(VSOC_REG_CLK_RST) & VSOC_CLKRST_PLL_LOCK, 0, "PLL_LOCK low right after CLK_EN");
    long c = b.wait_reg(VSOC_REG_CLK_RST, VSOC_CLKRST_PLL_LOCK, VSOC_CLKRST_PLL_LOCK, 200);
    b.check(c >= 10 && c <= 20, "PLL lock time %ld cycles, expected ~%d", c, VSOC_PLL_LOCK_CYCLES);
    b.eq(b.rd(VSOC_REG_RING_LEN), 0xFFFFFFFF, "ENG gated before SOFT_RST (RST_DONE=0)");
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST | VSOC_CLKRST_GATED);
    b.eq(b.rd(VSOC_REG_CLK_RST) & (VSOC_CLKRST_RST_DONE | VSOC_CLKRST_SOFT_RST), 0, "RST_DONE low during reset, SOFT_RST reads 0");
    c = b.wait_reg(VSOC_REG_CLK_RST, VSOC_CLKRST_RST_DONE, VSOC_CLKRST_RST_DONE, 200);
    b.check(c >= 4 && c <= 12, "soft reset took %ld cycles, expected ~%d", c, VSOC_SOFT_RST_CYCLES);
    b.wr(VSOC_REG_RING_LEN, 16);
    b.wr(VSOC_REG_SCRATCH, 0xCAFE);
    // clock off: state retained, ENG inaccessible
    b.wr(VSOC_REG_CLK_RST, 0);
    b.eq(b.rd(VSOC_REG_CLK_RST) & VSOC_CLKRST_PLL_LOCK, 0, "PLL_LOCK drops with CLK_EN=0");
    b.eq(b.rd(VSOC_REG_RING_LEN), 0xFFFFFFFF, "ENG read while clock off");
    b.eq(b.rd(VSOC_REG_SCRATCH), 0xCAFE, "AON still accessible while clock off");
    // SOFT_RST requested while the clock is off is ignored
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_SOFT_RST | VSOC_CLKRST_GATED);
    b.step(20);
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN);
    b.wait_reg(VSOC_REG_CLK_RST, VSOC_CLKRST_PLL_LOCK, VSOC_CLKRST_PLL_LOCK, 200);
    b.eq(b.rd(VSOC_REG_CLK_RST) & VSOC_CLKRST_RST_DONE, VSOC_CLKRST_RST_DONE, "RST_DONE retained across clock gating");
    b.eq(b.rd(VSOC_REG_RING_LEN), 16, "ENG state retained across gating, SOFT_RST-while-off ignored");
    // a real soft reset clears the engine
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST);
    b.wait_reg(VSOC_REG_CLK_RST, VSOC_CLKRST_RST_DONE, VSOC_CLKRST_RST_DONE, 200);
    b.eq(b.rd(VSOC_REG_RING_LEN), 0, "SOFT_RST clears engine registers");
    b.eq(b.rd(VSOC_REG_SCRATCH), 0xCAFE, "SOFT_RST does not clear AON registers");
}

static void t_gated_access(Bench &b)
{
    b.wr(VSOC_REG_RING_LEN, 8);
    b.eq(b.rd(VSOC_REG_CLK_RST) & VSOC_CLKRST_GATED, VSOC_CLKRST_GATED, "GATED_ACCESS set by gated write");
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_GATED);   // W1C
    b.eq(b.rd(VSOC_REG_CLK_RST) & VSOC_CLKRST_GATED, 0, "GATED_ACCESS W1C");
    b.bringup();
    b.eq(b.rd(VSOC_REG_RING_LEN), 0, "gated write was dropped");
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_GATED);
    b.wr(VSOC_REG_RING_LEN, 32);
    // force the clock off through the fault injector
    b.wr(VSOC_REG_FAULT_INJ, VSOC_FI_CLKGATE_FORCE);
    b.eq(b.rd(VSOC_REG_RING_LEN), 0xFFFFFFFF, "ENG read under CLKGATE_FORCE");
    b.eq(b.rd(VSOC_REG_CLK_RST) & VSOC_CLKRST_GATED, VSOC_CLKRST_GATED, "GATED_ACCESS set under CLKGATE_FORCE");
    b.wr(VSOC_REG_RING_LEN, 64);                  // dropped
    b.wr(VSOC_REG_SCRATCH, 0x77);
    b.eq(b.rd(VSOC_REG_SCRATCH), 0x77, "AON works under CLKGATE_FORCE");
    b.eq(b.rd(VSOC_REG_ID_VER), VSOC_ID_VER_VALUE, "ID readable under CLKGATE_FORCE");
    b.wr(VSOC_REG_FAULT_INJ, 0);
    b.eq(b.rd(VSOC_REG_RING_LEN), 32, "ENG value retained, gated write dropped");
}

static void t_ring_cfg_lock(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 4);
    b.run();
    b.wr(VSOC_REG_RING_BASE_LO, 0x2000);
    b.wr(VSOC_REG_RING_BASE_HI, 0x5);
    b.wr(VSOC_REG_RING_LEN, 8);
    b.eq(b.rd(VSOC_REG_RING_BASE_LO), uint32_t(RING), "RING_BASE_LO locked while RUN");
    b.eq(b.rd(VSOC_REG_RING_BASE_HI), 0, "RING_BASE_HI locked while RUN");
    b.eq(b.rd(VSOC_REG_RING_LEN), 4, "RING_LEN locked while RUN");
    b.wr(VSOC_REG_CTRL, 0);
    b.wr(VSOC_REG_TAIL_PTR, 2);
    b.wr(VSOC_REG_RING_LEN, 4);
    b.eq(b.rd(VSOC_REG_TAIL_PTR), 0, "RING_LEN write re-initialises TAIL");
    b.eq(b.rd(VSOC_REG_HEAD_PTR), 0, "RING_LEN write re-initialises HEAD");
    b.wr(VSOC_REG_RING_BASE_LO, 0x2000);
    b.eq(b.rd(VSOC_REG_RING_BASE_LO), 0x2000, "RING_BASE writable while stopped");
}

static void t_dma_single(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 8);
    auto data = b.rand_bytes(256);
    b.mem.wbuf(SRC, data);
    b.mem.w32(DST - 4, 0x11111111);      // guard words around the destination
    b.mem.w32(DST + 256, 0x22222222);
    b.run();
    b.check(!b.m.busy(), "busy with an empty ring");
    b.submit(SRC, DST, 256);
    b.check(b.m.busy(), "not busy after doorbell");
    b.wait_head(1);
    check_copy(b, 0, SRC, DST, data);
    b.eq(b.mem.r32(DST - 4), 0x11111111, "guard word before dst");
    b.eq(b.mem.r32(DST + 256), 0x22222222, "guard word after dst");
    b.eq(b.desc_word(0, VSOC_DESC_FLAGS), VSOC_DFLAG_DONE | VSOC_DFLAG_IOC, "flags write-back value");
    b.eq(b.rd(VSOC_REG_CRC_RESULT), Bench::zcrc(data), "CRC_RESULT");
    b.eq(b.rd(VSOC_REG_DONE_COUNT), 1, "DONE_COUNT");
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE, "IRQ_STATUS.DONE");
    b.eq(uint32_t(b.m.msi_count()), 1, "one MSI");
    b.check(b.m.irq_level(), "irq_level asserted");
    b.eq(b.rd(VSOC_REG_STATUS) & 0xF, VSOC_STATUS_IDLE | VSOC_STATUS_RUN, "STATUS idle+run");
    b.check(!b.m.busy(), "busy after completion");
    // 6 fetch reads + 64 reads + 64 writes + crc + flags = 136 memory operations
    b.eq(uint32_t(b.m.mem_ops()), 6 + 64 + 64 + 2, "memory transaction count");
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_DONE);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), 0, "W1C clears DONE");
    b.check(!b.m.irq_level(), "irq_level drops after ack");
    b.eq(uint32_t(b.m.msi_count()), 1, "no extra MSI after ack");
}

static void t_dma_multi_wrap(Bench &b)
{
    b.bringup();
    const uint32_t LEN = 4, N = 10;
    b.ring_setup(RING, LEN);
    b.run();
    std::vector<std::vector<uint8_t>> data(N);
    std::vector<uint64_t> src(N), dst(N);
    std::vector<uint32_t> slot(N);
    uint32_t submitted = 0, done = 0;
    long guard = 0;
    while (done < N && guard++ < 1000) {
        uint32_t head = b.rd(VSOC_REG_HEAD_PTR);
        // reclaim completed descriptors in order
        while (done < submitted && slot[done] != head &&
               (b.desc_word(slot[done], VSOC_DESC_FLAGS) & VSOC_DFLAG_DONE)) {
            check_copy(b, slot[done], src[done], dst[done], data[done]);
            done++;
        }
        // submit while the ring is not full (one slot always empty)
        while (submitted < N && (b.tail() + 1) % LEN != head && submitted - done < LEN - 1) {
            uint32_t n = 4 * (1 + b.rng() % 128);
            data[submitted] = b.rand_bytes(n);
            src[submitted]  = SRC + submitted * 0x1000;
            dst[submitted]  = DST + submitted * 0x1000;
            b.mem.wbuf(src[submitted], data[submitted]);
            slot[submitted] = b.tail();
            b.submit(src[submitted], dst[submitted], n);
            submitted++;
        }
        b.step(50);
    }
    b.eq(done, N, "descriptors reclaimed");
    b.eq(b.rd(VSOC_REG_DONE_COUNT), N, "DONE_COUNT");
    b.eq(b.rd(VSOC_REG_HEAD_PTR), N % LEN, "HEAD wrapped");
}

static void t_dma_64bit(Bench &b)
{
    b.bringup();
    const uint64_t ring = 0x0000000123456000ull;
    const uint64_t src  = 0x0000000200001000ull;
    const uint64_t dst  = 0x00000001FFFFFFE0ull;   // copy crosses the 4 GiB boundary
    b.ring_setup(ring, 2);
    auto data = b.rand_bytes(128);
    b.mem.wbuf(src, data);
    b.run();
    b.submit(src, dst, 128);
    b.wait_head(1);
    check_copy(b, 0, src, dst, data);
    b.eq(b.mem.r32(0xFFFFFFE0), 0, "no aliasing into low 4 GiB (dst)");
    b.eq(b.mem.r32(0x00001000), 0, "no aliasing into low 4 GiB (src)");
    b.eq(b.mem.r32(0x23456000 + VSOC_DESC_FLAGS), 0, "no aliasing into low 4 GiB (ring)");
}

static void t_desc_not_owned(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 4);
    b.run();
    b.mem.w32(DST, 0xABABABAB);
    b.submit(SRC, DST, 64, VSOC_DFLAG_IOC);          // OWN missing
    b.wait_head(1);
    uint32_t st = b.rd(VSOC_REG_STATUS);
    b.check(st & VSOC_STATUS_HALTED, "engine halted (STATUS 0x%08x)", st);
    b.eq(VSOC_STATUS_ERR(st), VSOC_ERR_NOT_OWNED, "STATUS error code");
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_ERR, "IRQ_STATUS.ERR");
    b.eq(b.desc_word(0, VSOC_DESC_FLAGS), VSOC_DFLAG_IOC, "not-owned descriptor left untouched");
    b.eq(b.mem.r32(DST), 0xABABABAB, "no data copied");
    // a good descriptor is not processed while halted
    auto data = b.rand_bytes(64);
    b.mem.wbuf(SRC, data);
    b.submit(SRC, DST, 64);
    b.step(300);
    b.eq(b.rd(VSOC_REG_HEAD_PTR), 1, "halted engine does not advance");
    // recovery: RUN=0 clears HALTED, RUN=1 resumes
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ERR);
    b.wr(VSOC_REG_CTRL, 0);
    b.check(!(b.rd(VSOC_REG_STATUS) & VSOC_STATUS_HALTED), "RUN=0 clears HALTED");
    b.run();
    b.wait_head(2);
    check_copy(b, 1, SRC, DST, data);
}

static void expect_desc_error(Bench &b, uint64_t src, uint64_t dst, uint32_t len, uint32_t code, const char *what)
{
    b.ring_setup(RING, 4);
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ALL);
    b.run();
    b.submit(src, dst, len);
    b.wait_head(1);
    uint32_t f = b.desc_word(0, VSOC_DESC_FLAGS);
    char n[96];
    snprintf(n, sizeof n, "%s: descriptor error code", what);
    b.eq(VSOC_DFLAG_ERR(f), code, n);
    b.check((f & (VSOC_DFLAG_OWN | VSOC_DFLAG_DONE)) == VSOC_DFLAG_DONE, "%s: flags 0x%x not handed back", what, f);
    snprintf(n, sizeof n, "%s: STATUS error code", what);
    b.eq(VSOC_STATUS_ERR(b.rd(VSOC_REG_STATUS)), code, n);
    b.check(b.rd(VSOC_REG_STATUS) & VSOC_STATUS_HALTED, "%s: not halted", what);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_ERR, "IRQ_STATUS.ERR");
    b.eq(b.rd(VSOC_REG_DONE_COUNT), 0, "DONE_COUNT unchanged on error");
}

static void t_desc_errors(Bench &b)
{
    b.bringup();
    expect_desc_error(b, SRC + 2, DST, 64, VSOC_ERR_ALIGN, "misaligned src");
    expect_desc_error(b, SRC, DST + 1, 64, VSOC_ERR_ALIGN, "misaligned dst");
    expect_desc_error(b, SRC, DST, 0, VSOC_ERR_LEN, "zero length");
    expect_desc_error(b, SRC, DST, 6, VSOC_ERR_LEN, "length not multiple of 4");
    expect_desc_error(b, SRC, DST, VSOC_MAX_XFER + 4, VSOC_ERR_LEN, "length > 64 KiB");
    // ring length that is not a power of two
    b.ring_setup(RING, 3);
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ALL);
    b.run();
    // TAIL is masked with RING_LEN-1 = 0b10, so use an index that survives
    // the mask; the error is reported when there is a descriptor to fetch.
    b.wr(VSOC_REG_TAIL_PTR, 2);
    b.step(20);
    uint32_t st = b.rd(VSOC_REG_STATUS);
    b.eq(VSOC_STATUS_ERR(st), VSOC_ERR_RING_CFG, "bad ring length error code");
    b.check(st & VSOC_STATUS_HALTED, "halted on bad ring length");
    b.eq(b.rd(VSOC_REG_HEAD_PTR), 0, "HEAD not advanced on ring config error");
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_ERR, "ERR irq on ring config error");
}

static void t_dma_max_len(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 2);
    b.max_lat = 0;
    auto data = b.rand_bytes(VSOC_MAX_XFER);
    b.mem.wbuf(SRC, data);
    b.run();
    b.submit(SRC, 0x100000, VSOC_MAX_XFER);
    b.wait_head(1, 2000000);
    check_copy(b, 0, SRC, 0x100000, data);
}

static void t_bus_error(Bench &b)
{
    b.bringup();
    // error in the middle of the source buffer
    b.mem.err.push_back({SRC + 128, SRC + 132});
    auto data = b.rand_bytes(256);
    b.mem.wbuf(SRC, data);
    b.ring_setup(RING, 4);
    b.run();
    b.submit(SRC, DST, 256);
    b.wait_head(1);
    uint32_t f = b.desc_word(0, VSOC_DESC_FLAGS);
    b.eq(VSOC_DFLAG_ERR(f), VSOC_ERR_BUS, "bus error code in descriptor");
    auto got = b.mem.rbuf(DST, 128);
    b.check(got == std::vector<uint8_t>(data.begin(), data.begin() + 128), "bytes before the fault were copied");
    b.eq(b.mem.r32(DST + 128), 0, "no data copied after the fault");
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_ERR, "ERR irq");
    // error while fetching the descriptor itself: no write-back possible
    b.mem.err.clear();
    b.mem.err.push_back({0x8000, 0x8020});
    b.ring_setup(0x8000, 2);
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ALL);
    b.run();
    b.wr(VSOC_REG_TAIL_PTR, 1);
    b.step(50);
    uint32_t st = b.rd(VSOC_REG_STATUS);
    b.eq(VSOC_STATUS_ERR(st), VSOC_ERR_BUS, "bus error on descriptor fetch");
    b.check(st & VSOC_STATUS_HALTED, "halted after fetch error");
}

static void t_crc_vectors(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 8);
    b.run();
    std::vector<std::vector<uint8_t>> vecs;
    const char *s = "12345678";
    vecs.emplace_back(s, s + 8);
    vecs.push_back(std::vector<uint8_t>(64, 0x00));
    vecs.push_back(std::vector<uint8_t>(64, 0xFF));
    for (size_t n : {4, 12, 1500, 4096}) vecs.push_back(b.rand_bytes(n));
    // known answer independent of zlib: CRC-32/ISO-HDLC("12345678") = 0x9AE0DAAF
    b.eq(Bench::zcrc(vecs[0]), 0x9AE0DAAF, "zlib reference sanity");
    uint32_t idx = 0;
    for (auto &v : vecs) {
        uint64_t src = SRC + idx * 0x2000, dst = DST + idx * 0x2000;
        b.mem.wbuf(src, v);
        b.submit(src, dst, uint32_t(v.size()));
        b.wait_head(idx + 1);
        check_copy(b, idx, src, dst, v);
        b.eq(b.rd(VSOC_REG_CRC_RESULT), Bench::zcrc(v), "CRC_RESULT");
        idx++;
    }
}

static void t_irq_mask(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 4, VSOC_IRQ_ALL);   // all masked
    b.run();
    b.submit(SRC, DST, 16);
    b.wait_head(1);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE, "status set even when masked");
    b.eq(uint32_t(b.m.msi_count()), 0, "no MSI while masked");
    b.check(!b.m.irq_level(), "no INTx level while masked");
    b.wr(VSOC_REG_IRQ_MASK, VSOC_IRQ_ALL & ~VSOC_IRQ_DONE);   // unmask with event pending
    b.step(2);
    b.eq(uint32_t(b.m.msi_count()), 1, "MSI on unmask with pending status");
    b.check(b.m.irq_level(), "INTx level after unmask");
    b.wr(VSOC_REG_IRQ_MASK, VSOC_IRQ_ALL);   // re-mask: no message
    b.step(2);
    b.eq(uint32_t(b.m.msi_count()), 1, "masking does not send MSI");
    // W1C only clears the bits written
    b.wr(VSOC_REG_IRQ_MASK, 0);
    b.submit(SRC, DST, 16, VSOC_DFLAG_IOC);   // not owned -> ERR
    b.wait_head(2);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE | VSOC_IRQ_ERR, "DONE and ERR pending");
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_WDOG);  // bit that is not set
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE | VSOC_IRQ_ERR, "W1C of a clear bit is a no-op");
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ERR);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE, "W1C clears only the written bit");
    b.wr(VSOC_REG_IRQ_STATUS, 0);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE, "writing 0 clears nothing");
}

// Same-cycle hardware event and W1C: the event must win.
static void t_irq_set_wins(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 8, 0);
    b.max_lat = 0;
    b.run();
    b.submit(SRC, DST, 16);
    b.wait_head(1);
    b.eq(uint32_t(b.m.msi_count()), 1, "first completion -> MSI");
    // second descriptor; DONE still pending (not acked) so no new MSI expected
    b.submit(SRC, DST, 16);
    long guard = 0;
    while (!(b.m.peek_events() & VSOC_IRQ_DONE) && guard++ < 10000) b.m.tick();
    b.check(guard < 10000, "completion event never seen");
    uint64_t msi_before = b.m.msi_count();
    // in the exact cycle the event fires, software acknowledges DONE
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_DONE);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE, "same-cycle event beats W1C");
    b.step(2);
    b.eq(uint32_t(b.m.msi_count() - msi_before), 1, "re-arm: MSI sent because ack left a bit pending");
    // event one cycle BEFORE the ack: ack clears it (this window is why the
    // driver must drain descriptors after acknowledging)
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_DONE);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), 0, "ack cleared");
    b.submit(SRC, DST, 16);
    guard = 0;
    while (!(b.m.peek_events() & VSOC_IRQ_DONE) && guard++ < 10000) b.m.tick();
    b.m.tick();                                 // event registered
    msi_before = b.m.msi_count();
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_DONE);  // software acks what it read
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), 0, "ack after the event clears it");
    b.eq(b.desc_word(2, VSOC_DESC_FLAGS) & VSOC_DFLAG_DONE, VSOC_DFLAG_DONE,
         "descriptor DONE is visible in memory before the status bit (drain finds it)");
}

static void t_watchdog(Bench &b)
{
    b.bringup();
    // 1) stall long enough during descriptor fetch: abort, no write-back
    b.ring_setup(RING, 4, 0);
    b.wr(VSOC_REG_FAULT_INJ, VSOC_FI_BUS_STALL | (200u << VSOC_FI_STALL_SHIFT));
    b.run(VSOC_CTRL_WDOG_EN | (4u << VSOC_CTRL_WDOG_SHIFT));   // 64 cycles
    b.submit(SRC, DST, 64);
    b.wait_head(1);
    uint32_t st = b.rd(VSOC_REG_STATUS);
    b.eq(VSOC_STATUS_ERR(st), VSOC_ERR_WDOG, "watchdog error in STATUS (fetch)");
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_WDOG, "WDOG irq");
    b.eq(b.desc_word(0, VSOC_DESC_FLAGS), VSOC_DFLAG_OWN | VSOC_DFLAG_IOC, "fetch-abort leaves descriptor unchanged");
    // 2) stall during the copy: descriptor handed back with ERR=WDOG
    b.wr(VSOC_REG_FAULT_INJ, VSOC_FI_BUS_STALL | (30u << VSOC_FI_STALL_SHIFT));
    b.ring_setup(RING, 4, 0);
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ALL);
    b.run(VSOC_CTRL_WDOG_EN | (16u << VSOC_CTRL_WDOG_SHIFT));  // 256 cycles
    b.submit(SRC, DST, 256);
    b.wait_head(1, 100000);
    uint32_t f = b.desc_word(0, VSOC_DESC_FLAGS);
    b.eq(VSOC_DFLAG_ERR(f), VSOC_ERR_WDOG, "copy-abort descriptor error code");
    b.check(f & VSOC_DFLAG_DONE, "copy-abort descriptor handed back");
    // 3) same stall, watchdog disabled: completes (slowly) and correctly
    b.ring_setup(RING, 4, 0);
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ALL);
    auto data = b.rand_bytes(256);
    b.mem.wbuf(SRC, data);
    b.run();
    b.submit(SRC, DST, 256);
    b.wait_head(1, 200000);
    check_copy(b, 0, SRC, DST, data);
    b.wr(VSOC_REG_FAULT_INJ, 0);
    // 4) watchdog fires while a response is outstanding: drained, next transfer clean
    b.min_lat = b.max_lat = 300;
    b.ring_setup(RING, 4, 0);
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_ALL);
    b.run(VSOC_CTRL_WDOG_EN | (8u << VSOC_CTRL_WDOG_SHIFT));   // 128 cycles < 300 latency
    b.submit(SRC, DST, 64);
    b.wait_head(1, 100000);
    b.eq(VSOC_STATUS_ERR(b.rd(VSOC_REG_STATUS)), VSOC_ERR_WDOG, "watchdog while waiting on memory");
    // Restart immediately. Without the drain state the aborted request's
    // response would still be in flight and would be consumed as the first
    // descriptor word of the next transfer.
    // The new ring and buffers live at different addresses, so a stale word
    // is detectably wrong rather than coincidentally equal.
    b.min_lat = 0; b.max_lat = 3;
    b.ring_setup(RING + 0x800, 4, 0);
    b.run();
    auto d2 = b.rand_bytes(64);
    b.mem.wbuf(SRC + 0x4000, d2);
    b.submit(SRC + 0x4000, DST + 0x4000, 64);
    b.wait_head(1);
    check_copy(b, 0, SRC + 0x4000, DST + 0x4000, d2);
    b.eq(VSOC_STATUS_ERR(b.rd(VSOC_REG_STATUS)), VSOC_ERR_NONE, "clean transfer after watchdog recovery");
}

static void t_fault_crc_corrupt(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 4);
    auto data = b.rand_bytes(128);
    b.mem.wbuf(SRC, data);
    b.wr(VSOC_REG_FAULT_INJ, VSOC_FI_CRC_CORRUPT);
    b.run();
    b.submit(SRC, DST, 128);
    b.wait_head(1);
    check_copy(b, 0, SRC, DST, data, 1);
    b.eq(b.rd(VSOC_REG_CRC_RESULT), Bench::zcrc(data) ^ 1, "CRC_RESULT corrupted");
}

static void t_fault_drop_irq(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 4, 0);
    b.wr(VSOC_REG_FAULT_INJ, VSOC_FI_DROP_IRQ);
    b.run();
    b.submit(SRC, DST, 16);
    b.wait_head(1);
    b.eq(b.rd(VSOC_REG_IRQ_STATUS), VSOC_IRQ_DONE, "status still set");
    b.eq(uint32_t(b.m.msi_count()), 0, "MSI dropped");
    b.check(b.m.irq_level(), "INTx level unaffected by DROP_IRQ");
    b.wr(VSOC_REG_FAULT_INJ, 0);
    b.wr(VSOC_REG_IRQ_STATUS, VSOC_IRQ_DONE);
    b.submit(SRC, DST, 16);
    b.wait_head(2);
    b.step(2);
    b.eq(uint32_t(b.m.msi_count()), 1, "MSI works again after fault cleared");
}

static long dma_latency(Bench &b, uint32_t fault)
{
    b.ring_setup(RING, 4, 0);
    b.wr(VSOC_REG_FAULT_INJ, fault);
    b.run();
    uint64_t t0 = b.m.cycle();
    b.submit(SRC, DST, 64);
    b.wait_head(1, 100000);
    return long(b.m.cycle() - t0);
}

static void t_fault_delay_done(Bench &b)
{
    b.bringup();
    b.max_lat = 0;
    long base = dma_latency(b, 0);
    long slow = dma_latency(b, VSOC_FI_DELAY_DONE | (0x40u << VSOC_FI_DELAY_SHIFT));   // 64*16 = 1024
    printf("    latency: normal %ld cycles, delayed %ld cycles\n", base, slow);
    b.check(slow - base >= 1024 && slow - base < 1024 + 40, "delay added %ld cycles, expected ~1024", slow - base);
}

static void t_fault_clkgate_midxfer(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 4, 0);
    auto data = b.rand_bytes(4096);
    b.mem.wbuf(SRC, data);
    b.run();
    b.submit(SRC, DST, 4096);
    b.step(500);
    b.wr(VSOC_REG_FAULT_INJ, VSOC_FI_CLKGATE_FORCE);
    b.step(5);
    uint64_t ops = b.m.mem_ops();
    b.eq(b.rd(VSOC_REG_HEAD_PTR), 0xFFFFFFFF, "HEAD unreadable while gated");
    b.step(2000);
    b.eq(uint32_t(b.m.mem_ops() - ops), 0, "engine frozen while gated");
    b.check(!b.m.busy(), "busy hint low while gated");
    b.wr(VSOC_REG_FAULT_INJ, 0);
    b.wait_head(1);
    check_copy(b, 0, SRC, DST, data);
}

static void t_soft_reset_midxfer(Bench &b)
{
    b.bringup();
    b.min_lat = b.max_lat = 50;
    b.ring_setup(RING, 4, 0);
    b.run();
    b.submit(SRC, DST, 4096);
    while (!b.m.outstanding()) b.m.tick();
    b.step(10);                                    // response still 40 cycles away
    b.wr(VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST);
    b.wait_reg(VSOC_REG_CLK_RST, VSOC_CLKRST_RST_DONE, VSOC_CLKRST_RST_DONE, 200);
    b.eq(b.rd(VSOC_REG_RING_LEN), 0, "engine reset");
    b.eq(b.rd(VSOC_REG_STATUS) & 0xFF, VSOC_STATUS_IDLE, "engine idle after reset");
    b.min_lat = 0; b.max_lat = 3;
    b.step(100);                                   // stale response arrives, discarded
    auto data = b.rand_bytes(256);
    b.mem.wbuf(SRC + 0x8000, data);
    b.ring_setup(RING + 0x800, 4, 0);
    b.run();
    b.submit(SRC + 0x8000, DST + 0x8000, 256);
    b.wait_head(1);
    check_copy(b, 0, SRC + 0x8000, DST + 0x8000, data);
}

static void t_run_stop(Bench &b)
{
    b.bringup();
    b.ring_setup(RING, 8, 0);
    b.run();
    auto d0 = b.rand_bytes(2048), d1 = b.rand_bytes(64);
    b.mem.wbuf(SRC, d0);
    b.mem.wbuf(SRC + 0x1000, d1);
    b.submit(SRC, DST, 2048);
    b.submit(SRC + 0x1000, DST + 0x1000, 64);
    b.step(200);
    b.wr(VSOC_REG_CTRL, 0);                       // stop while busy
    b.wait_idle();
    b.eq(b.rd(VSOC_REG_HEAD_PTR), 1, "in-flight descriptor finished, next one not started");
    check_copy(b, 0, SRC, DST, d0);
    b.run();
    b.wait_head(2);
    check_copy(b, 1, SRC + 0x1000, DST + 0x1000, d1);
}

// ============================================================================
struct TestCase {
    const char *name;
    void (*fn)(Bench &);
    bool vcd;
};

static const TestCase TESTS[] = {
    {"reset_values", t_reset_values, true},
    {"csr_rw", t_csr_rw, true},
    {"clock_reset_seq", t_clock_reset_seq, true},
    {"gated_access", t_gated_access, true},
    {"ring_cfg_lock", t_ring_cfg_lock, true},
    {"dma_single", t_dma_single, true},
    {"dma_multi_wrap", t_dma_multi_wrap, true},
    {"dma_64bit", t_dma_64bit, true},
    {"dma_max_len", t_dma_max_len, false},
    {"desc_not_owned", t_desc_not_owned, true},
    {"desc_errors", t_desc_errors, true},
    {"bus_error", t_bus_error, true},
    {"crc_vectors", t_crc_vectors, false},
    {"irq_mask_w1c", t_irq_mask, true},
    {"irq_set_wins", t_irq_set_wins, true},
    {"watchdog", t_watchdog, true},
    {"fault_crc_corrupt", t_fault_crc_corrupt, true},
    {"fault_drop_irq", t_fault_drop_irq, true},
    {"fault_delay_done", t_fault_delay_done, true},
    {"fault_clkgate_midxfer", t_fault_clkgate_midxfer, true},
    {"soft_reset_midxfer", t_soft_reset_midxfer, true},
    {"run_stop", t_run_stop, true},
};

int main(int argc, char **argv)
{
    Verilated::commandArgs(argc, argv);
    std::vector<std::string> sel;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--list") {
            for (auto &t : TESTS) printf("%s\n", t.name);
            return 0;
        }
        if (a == "--no-vcd") { g_vcd = false; continue; }
        if (a[0] == '+') continue;   // verilator plusargs
        sel.push_back(a);
    }
    int pass = 0, total = 0;
    bool vcd_default = g_vcd;
    for (auto &t : TESTS) {
        if (!sel.empty() && std::find(sel.begin(), sel.end(), t.name) == sel.end()) continue;
        total++;
        g_vcd = vcd_default && t.vcd;
        uint64_t cycles;
        bool ok;
        {
            Bench b(t.name, uint32_t(std::hash<std::string>{}(t.name)));
            printf("RUN  %s\n", t.name);
            t.fn(b);
            cycles = b.m.cycle();
            ok = b.fails.empty();
        }
        printf("TEST %s %s cycles=%" PRIu64 "\n", t.name, ok ? "PASS" : "FAIL", cycles);
        fflush(stdout);
        pass += ok;
    }
    if (total == 0) {
        fprintf(stderr, "no test matched\n");
        return 2;
    }
    printf("SUMMARY %d/%d\n", pass, total);
    return pass == total ? 0 : 1;
}
