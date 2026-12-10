// =============================================================================
// vsoc_model.h -- C++ wrapper around the Verilated vsoc_dma_accel RTL
//
// Used by:
//   * sim/main.cpp        standalone RTL verification (memory = local model)
//   * sim/vsoc_bridge.cpp QEMU co-simulation server (memory = guest RAM via QEMU)
//
// The memory port is exposed *non-blocking*: after a tick the caller asks
// whether the RTL issued a request (take_req) and answers it whenever the data
// is available (give_rsp), possibly many cycles later. This is what lets the
// QEMU bridge keep servicing MMIO while a DMA request is in flight
// (see docs/ARCHITECTURE.md section 6, "deadlock rule").
// =============================================================================
#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>

#include "Vvsoc_dma_accel.h"
#include "Vvsoc_dma_accel___024root.h"
#include "verilated.h"
#include "verilated_vcd_c.h"

struct MemReq {
    bool     write;
    uint64_t addr;
    uint32_t wdata;
};

class VsocModel {
public:
    explicit VsocModel(const std::string &vcd_path = "")
        : ctx_(new VerilatedContext), top_(new Vvsoc_dma_accel(ctx_.get(), "top"))
    {
        if (!vcd_path.empty()) {
            ctx_->traceEverOn(true);
            vcd_.reset(new VerilatedVcdC);
            top_->trace(vcd_.get(), 99);
            vcd_->open(vcd_path.c_str());
        }
        top_->clk = 0;
        top_->rst_n = 0;
        idle_inputs();
        top_->eval();
    }

    ~VsocModel()
    {
        if (vcd_) vcd_->close();
        top_->final();
    }

    VsocModel(const VsocModel &) = delete;
    VsocModel &operator=(const VsocModel &) = delete;

    // ------------------------------------------------------------- clocking
    // One full clock cycle. Handshakes are sampled just before the rising
    // edge, exactly as the RTL sees them.
    void tick()
    {
        top_->mem_req_ready = outstanding_ ? 0 : 1;
        top_->mem_rsp_valid = rsp_valid_ ? 1 : 0;
        top_->mem_rsp_rdata = rsp_data_;
        top_->mem_rsp_err   = rsp_err_ ? 1 : 0;

        top_->clk = 0;
        top_->eval();
        dump(cycle_ * 10);

        const bool acc = top_->mem_req_valid && top_->mem_req_ready;
        MemReq r{static_cast<bool>(top_->mem_req_write), top_->mem_req_addr, top_->mem_req_wdata};
        const bool rsp_fire = top_->mem_rsp_valid && top_->mem_rsp_ready;

        top_->clk = 1;
        top_->eval();
        dump(cycle_ * 10 + 5);

        if (acc) {
            outstanding_ = true;
            have_req_    = true;
            req_         = r;
            mem_ops_++;
        }
        if (rsp_fire) {
            rsp_valid_   = false;
            outstanding_ = false;
        }
        if (top_->msi_req) msi_count_++;
        cycle_++;
        if (post_tick) post_tick();
    }

    // Called after every clock edge (memory model / bridge servicing hook).
    std::function<void()> post_tick;

    void reset(int cycles = 4)
    {
        top_->rst_n = 0;
        idle_inputs();
        for (int i = 0; i < cycles; i++) tick();
        top_->rst_n = 1;
        tick();
        have_req_ = outstanding_ = rsp_valid_ = false;
    }

    // Evaluate combinational logic for the *current* cycle without clocking,
    // and return the interrupt events the engine is raising this cycle.
    uint8_t peek_events()
    {
        top_->clk = 0;
        top_->eval();
        return top_->rootp->vsoc_dma_accel__DOT__irq_ev;
    }

    // ------------------------------------------------------------- CSR port
    // Each access is one request cycle; the registered response is valid
    // after that edge.
    void csr_write(uint32_t off, uint32_t val)
    {
        top_->csr_req_valid = 1;
        top_->csr_req_write = 1;
        top_->csr_req_addr  = off & 0xFFF;
        top_->csr_req_wdata = val;
        tick();
        top_->csr_req_valid = 0;
        top_->csr_req_write = 0;
    }

    uint32_t csr_read(uint32_t off)
    {
        top_->csr_req_valid = 1;
        top_->csr_req_write = 0;
        top_->csr_req_addr  = off & 0xFFF;
        top_->csr_req_wdata = 0;
        tick();
        top_->csr_req_valid = 0;
        if (!top_->csr_rsp_valid) {
            fprintf(stderr, "csr_read: no response at cycle %llu\n",
                    static_cast<unsigned long long>(cycle_));
        }
        return top_->csr_rsp_rdata;
    }

    // ---------------------------------------------------------- memory port
    bool has_req() const { return have_req_; }
    MemReq take_req()
    {
        have_req_ = false;
        return req_;
    }
    // Provide the response for the outstanding request. It is presented on
    // the response channel until the RTL accepts it.
    void give_rsp(uint32_t data, bool err)
    {
        rsp_valid_ = true;
        rsp_data_  = data;
        rsp_err_   = err;
    }
    bool outstanding() const { return outstanding_; }
    bool rsp_pending() const { return rsp_valid_; }

    // ---------------------------------------------------------- status
    bool     busy() const { return top_->busy; }
    bool     irq_level() const { return top_->irq_level; }
    bool     msi_now() const { return top_->msi_req; }
    uint64_t cycle() const { return cycle_; }
    uint64_t msi_count() const { return msi_count_; }
    uint64_t mem_ops() const { return mem_ops_; }
    Vvsoc_dma_accel *top() { return top_.get(); }
    // stop dumping waveforms after this many cycles (keeps long runs small)
    void set_vcd_limit(uint64_t cycles) { vcd_limit_ = cycles; }
    void flush_vcd() { if (vcd_) vcd_->flush(); }

private:
    void idle_inputs()
    {
        top_->csr_req_valid = 0;
        top_->csr_req_write = 0;
        top_->csr_req_addr  = 0;
        top_->csr_req_wdata = 0;
        top_->mem_req_ready = 1;
        top_->mem_rsp_valid = 0;
        top_->mem_rsp_rdata = 0;
        top_->mem_rsp_err   = 0;
    }
    void dump(uint64_t t)
    {
        if (vcd_ && cycle_ < vcd_limit_) vcd_->dump(t);
    }

    std::unique_ptr<VerilatedContext> ctx_;
    std::unique_ptr<Vvsoc_dma_accel>  top_;
    std::unique_ptr<VerilatedVcdC>    vcd_;

    uint64_t vcd_limit_   = ~0ull;
    uint64_t cycle_       = 0;
    uint64_t msi_count_   = 0;
    uint64_t mem_ops_     = 0;
    bool     have_req_    = false;
    bool     outstanding_ = false;
    bool     rsp_valid_   = false;
    uint32_t rsp_data_    = 0;
    bool     rsp_err_     = false;
    MemReq   req_{};
};
