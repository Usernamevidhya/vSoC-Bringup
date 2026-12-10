// =============================================================================
// vsoc_dma_accel.v -- PCIe-attached DMA + CRC-32 accelerator (pre-silicon model)
//
//   * CSR slave port      : 32-bit, 1 request/cycle, response 1 cycle later
//   * Memory master port  : 64-bit address, 32-bit data, valid/ready request
//                           channel + valid/ready response channel,
//                           one transaction outstanding
//   * Interrupt outputs   : msi_req (1-cycle message pulse), irq_level (INTx)
//
// Clocking / reset (see docs/ARCHITECTURE.md section 3):
//   * Single clock `clk`. No clock-domain crossings.
//   * `rst_n` : synchronous, active low. Resets everything (power-on / PCI reset).
//   * Always-on (AON) logic: ID, CLK_RST, IRQ_*, FAULT_INJ, SCRATCH.
//   * Engine (ENG) logic advances only when eng_ce = CLK_EN & PLL_LOCK &
//     ~FAULT_INJ.CLKGATE_FORCE. This models a gated clock with a clock
//     enable; a synthesis flow would map it onto an integrated clock-gating
//     cell. Engine state is retained while gated.
//   * Engine reset: rst_n, or the SOFT_RST sequence (SOFT_RST_CYCLES engine
//     cycles). After power-on the engine is held "not ready" (RST_DONE=0)
//     until software performs CLK_EN -> wait PLL_LOCK -> SOFT_RST -> wait RST_DONE.
//   * An ENG register access while the engine is not ready returns
//     0xFFFFFFFF on read, drops writes, and sets CLK_RST.GATED_ACCESS.
//
// Interrupt rules:
//   * IRQ_STATUS is W1C. Same-cycle hardware event and software clear:
//     the event wins (status_next = (status & ~w1c) | event).
//   * pending = |(IRQ_STATUS & ~IRQ_MASK).
//   * An MSI is sent when pending becomes 1, or when software writes
//     IRQ_STATUS / unmasks a bit and pending is still 1 afterwards
//     ("re-arm on acknowledge"). Events while already pending are coalesced.
// =============================================================================
`timescale 1ns/1ps
`default_nettype none
`include "vsoc_dma_pkg.vh"

module vsoc_dma_accel #(
    // Modelled PLL / clock-tree settle time after CLK_EN (1..65536 cycles).
    // 16 keeps unit tests fast; the QEMU co-simulation build uses 64. There
    // the PLL counter advances with bus activity (see the busy hint below),
    // so a driver that does not poll PLL_LOCK misbehaves on every run.
    parameter integer PLL_LOCK_CYCLES = 16,
    parameter integer SOFT_RST_CYCLES = 8
) (
    input  wire        clk,
    input  wire        rst_n,

    // ---------------- CSR slave port
    input  wire        csr_req_valid,
    input  wire        csr_req_write,
    input  wire [11:0] csr_req_addr,
    input  wire [31:0] csr_req_wdata,
    output reg         csr_rsp_valid,
    output reg  [31:0] csr_rsp_rdata,

    // ---------------- memory master port
    output wire        mem_req_valid,
    input  wire        mem_req_ready,
    output wire        mem_req_write,
    output wire [63:0] mem_req_addr,
    output wire [31:0] mem_req_wdata,
    input  wire        mem_rsp_valid,
    output wire        mem_rsp_ready,
    input  wire [31:0] mem_rsp_rdata,
    input  wire        mem_rsp_err,

    // ---------------- interrupts / simulation scheduling
    output reg         msi_req,
    output wire        irq_level,
    output wire        busy
);

    // =========================================================================
    // FSM encoding (visible in STATUS[7:4])
    // =========================================================================
    localparam [63:0] OFF_FLAGS = {59'd0, `VSOC_DESC_FLAGS};
    localparam [63:0] OFF_CRC   = {59'd0, `VSOC_DESC_CRC};
    localparam integer PLL_LAST_I = PLL_LOCK_CYCLES - 1;
    localparam [15:0] PLL_LAST  = PLL_LAST_I[15:0];
    localparam [3:0]  SRST_LEN  = SOFT_RST_CYCLES[3:0];

    localparam [3:0] S_IDLE     = 4'd0,
                     S_FETCH    = 4'd1,
                     S_CHECK    = 4'd2,
                     S_RD       = 4'd3,
                     S_WR       = 4'd4,
                     S_DELAY    = 4'd5,
                     S_WB_CRC   = 4'd6,
                     S_WB_FLAGS = 4'd7,
                     S_ADV      = 4'd8,
                     S_DRAIN    = 4'd9;

    // =========================================================================
    // Always-on registers
    // =========================================================================
    reg         clk_en_r;
    reg  [15:0] pll_cnt;
    reg         pll_lock;
    reg  [3:0]  rst_cnt;
    reg         rst_done;
    reg         gated_access;
    reg  [2:0]  irq_status;
    reg  [2:0]  irq_mask;
    reg  [31:0] fault_inj;
    reg  [31:0] scratch;

    wire        fi_clkgate   = fault_inj[`VSOC_FI_CLKGATE_FORCE];
    wire        fi_delay     = fault_inj[`VSOC_FI_DELAY_DONE];
    wire        fi_crc       = fault_inj[`VSOC_FI_CRC_CORRUPT];
    wire        fi_drop_irq  = fault_inj[`VSOC_FI_DROP_IRQ];
    wire        fi_stall     = fault_inj[`VSOC_FI_BUS_STALL];
    wire [7:0]  fi_delay_amt = fault_inj[15:8];
    wire [7:0]  fi_stall_amt = fault_inj[23:16];

    wire eng_ce  = clk_en_r & pll_lock & ~fi_clkgate;  // engine clock enable
    wire eng_ok  = eng_ce & rst_done;                  // ENG CSRs accessible
    wire eng_rst = ~rst_n | (rst_cnt != 4'd0);         // engine reset

    // =========================================================================
    // CSR decode
    // =========================================================================
    wire [11:0] a        = csr_req_addr;
    wire        aligned  = (a[1:0] == 2'b00);
    wire        csr_wr   = csr_req_valid &  csr_req_write & aligned;
    wire        csr_rd   = csr_req_valid & ~csr_req_write;
    wire [31:0] wd       = csr_req_wdata;

    wire is_eng_reg = (a == `VSOC_REG_CTRL)         | (a == `VSOC_REG_STATUS)      |
                      (a == `VSOC_REG_RING_BASE_LO) | (a == `VSOC_REG_RING_BASE_HI)|
                      (a == `VSOC_REG_RING_LEN)     | (a == `VSOC_REG_TAIL_PTR)    |
                      (a == `VSOC_REG_HEAD_PTR)     | (a == `VSOC_REG_CRC_RESULT)  |
                      (a == `VSOC_REG_DONE_COUNT);

    wire gated_hit = csr_req_valid & aligned & is_eng_reg & ~eng_ok;
    wire eng_wr    = csr_wr & is_eng_reg & eng_ok;

    wire wr_clkrst = csr_wr & (a == `VSOC_REG_CLK_RST);
    wire wr_irqst  = csr_wr & (a == `VSOC_REG_IRQ_STATUS);
    wire wr_irqmsk = csr_wr & (a == `VSOC_REG_IRQ_MASK);

    // =========================================================================
    // Engine registers (declared here, driven in the engine block)
    // =========================================================================
    reg         ctrl_run;
    reg         wdog_en;
    reg  [15:0] wdog_timeout;
    reg  [63:5] ring_base;
    reg  [10:0] ring_len;
    reg  [9:0]  tail;
    reg  [9:0]  head;
    reg  [31:0] crc_result;
    reg  [31:0] done_count;
    reg  [3:0]  state;
    reg         halted;
    reg  [3:0]  last_err;

    reg  [3:0]  err;          // error of the descriptor in flight
    reg         err_mode;     // error handling in progress (watchdog off)
    reg         desc_valid;   // descriptor fetched & owned -> may write back
    reg  [2:0]  fw;           // fetch word index
    reg  [63:0] d_src, d_dst;
    reg  [31:0] d_len, d_flags;
    reg  [16:0] off;
    reg  [31:0] crc;
    reg  [11:0] dly_cnt;
    reg  [20:0] wd_cnt;

    reg         mreq_valid;
    reg         mreq_write;
    reg  [63:0] mreq_addr;
    reg  [31:0] mreq_wdata;
    reg  [7:0]  stall_cnt;
    reg         waiting;

    wire [9:0]  idx_mask    = ring_len[9:0] - 10'd1;
    wire        ring_len_ok = (ring_len >= 11'd2) && (ring_len <= 11'd1024) &&
                              ((ring_len & (ring_len - 11'd1)) == 11'd0);
    wire [63:0] desc_addr   = {ring_base, 5'b0} + {49'd0, head, 5'b0};

    // =========================================================================
    // Memory port handshakes
    // =========================================================================
    assign mem_req_valid = mreq_valid & (stall_cnt == 8'd0) & eng_ce & ~eng_rst;
    assign mem_req_write = mreq_write;
    assign mem_req_addr  = mreq_addr;
    assign mem_req_wdata = mreq_wdata;
    // Always ready while clocked: responses that arrive when the engine is
    // not waiting (e.g. after a soft reset mid-transaction) are discarded.
    assign mem_rsp_ready = eng_ce & ~eng_rst;

    wire acc      = mem_req_valid & mem_req_ready;
    wire rsp_fire = mem_rsp_valid & mem_rsp_ready;
    wire rsp_take = rsp_fire & waiting;
    wire rsp_err  = mem_rsp_err;

    // =========================================================================
    // CRC-32 (IEEE 802.3, reflected 0xEDB88320), one 32-bit word per cycle,
    // bytes consumed little-endian (byte 0 = bits [7:0] first).
    // =========================================================================
    /* verilator lint_off BLKSEQ */
    function [31:0] crc32_byte;
        input [31:0] c;
        input [7:0]  b;
        integer i;
        reg [31:0] x;
        begin
            x = c ^ {24'd0, b};
            for (i = 0; i < 8; i = i + 1)
                x = x[0] ? ((x >> 1) ^ 32'hEDB8_8320) : (x >> 1);
            crc32_byte = x;
        end
    endfunction
    /* verilator lint_on BLKSEQ */

    function [31:0] crc32_word;
        input [31:0] c;
        input [31:0] w;
        begin
            crc32_word = crc32_byte(crc32_byte(crc32_byte(crc32_byte(
                             c, w[7:0]), w[15:8]), w[23:16]), w[31:24]);
        end
    endfunction

    wire [31:0] crc_out = fi_crc ? (~crc ^ 32'd1) : ~crc;

    /* verilator lint_off UNUSEDSIGNAL */
    function [31:0] wb_flags;
        input [31:0] f;
        input [3:0]  e;
        begin
            // keep software bits [31:8]; OWN=0, DONE=1, IOC preserved, ERR=e
            wb_flags = {f[31:8], e, 1'b0, 1'b1, f[`VSOC_DFLAG_IOC], 1'b0};
        end
    endfunction
    /* verilator lint_on UNUSEDSIGNAL */

    // =========================================================================
    // Engine events (one engine cycle wide, generated in S_ADV)
    // =========================================================================
    wire adv     = eng_ce & ~eng_rst & (state == S_ADV);
    wire ev_done = adv & (err == `VSOC_ERR_NONE) & d_flags[`VSOC_DFLAG_IOC];
    wire ev_err  = adv & (err != `VSOC_ERR_NONE) & (err != `VSOC_ERR_WDOG);
    wire ev_wdog = adv & (err == `VSOC_ERR_WDOG);
    wire [2:0] irq_ev /*verilator public_flat_rd*/ = {ev_wdog, ev_err, ev_done};

    // =========================================================================
    // AON: clock control, reset sequencer, sticky flags, scratch, fault inj
    // =========================================================================
    always @(posedge clk) begin
        if (!rst_n) begin
            clk_en_r     <= 1'b0;
            pll_cnt      <= 16'd0;
            pll_lock     <= 1'b0;
            rst_cnt      <= 4'd0;
            rst_done     <= 1'b0;
            gated_access <= 1'b0;
            fault_inj    <= 32'd0;
            scratch      <= 32'd0;
        end else begin
            // clock enable and modelled PLL/clock-tree settle time
            if (wr_clkrst)
                clk_en_r <= wd[`VSOC_CLKRST_CLK_EN];
            if (!clk_en_r) begin
                pll_cnt  <= 16'd0;
                pll_lock <= 1'b0;
            end else if (!pll_lock) begin
                if (pll_cnt == PLL_LAST) pll_lock <= 1'b1;
                else                                pll_cnt  <= pll_cnt + 16'd1;
            end

            // soft reset: only takes effect while the engine clock runs
            if (wr_clkrst && wd[`VSOC_CLKRST_SOFT_RST] && eng_ce) begin
                rst_cnt  <= SRST_LEN;
                rst_done <= 1'b0;
            end else if (eng_ce && rst_cnt != 4'd0) begin
                rst_cnt <= rst_cnt - 4'd1;
                if (rst_cnt == 4'd1) rst_done <= 1'b1;
            end

            // GATED_ACCESS: sticky, W1C, set wins
            gated_access <= (gated_access & ~(wr_clkrst & wd[`VSOC_CLKRST_GATED])) | gated_hit;

            if (csr_wr && a == `VSOC_REG_FAULT_INJ) fault_inj <= wd & `VSOC_FI_WRITABLE_MASK;
            if (csr_wr && a == `VSOC_REG_SCRATCH)   scratch   <= wd;
        end
    end

    // =========================================================================
    // AON: interrupt controller
    // =========================================================================
    wire [2:0] irq_w1c     = wr_irqst ? wd[2:0] : 3'b000;
    wire [2:0] irq_st_nx   = (irq_status & ~irq_w1c) | irq_ev;       // event wins
    wire [2:0] irq_mask_nx = wr_irqmsk ? wd[2:0] : irq_mask;
    wire       unmask_wr   = wr_irqmsk & (|(irq_mask & ~wd[2:0]));
    wire       pend_cur    = |(irq_status & ~irq_mask);
    wire       pend_nx     = |(irq_st_nx  & ~irq_mask_nx);
    wire       msi_fire    = pend_nx & (~pend_cur | wr_irqst | unmask_wr);

    always @(posedge clk) begin
        if (!rst_n) begin
            irq_status <= 3'b000;
            irq_mask   <= `VSOC_IRQ_ALL;    // everything masked out of reset
            msi_req    <= 1'b0;
        end else begin
            irq_status <= irq_st_nx;
            irq_mask   <= irq_mask_nx;
            msi_req    <= msi_fire & ~fi_drop_irq;
        end
    end

    assign irq_level = pend_cur;

    // =========================================================================
    // CSR read path (registered response)
    // =========================================================================
    reg [31:0] rd_mux;
    always @(*) begin
        case (a)
            `VSOC_REG_ID_VER:       rd_mux = `VSOC_ID_VER_VALUE;
            // PLL_LOCK is reported qualified by CLK_EN so that it drops in the
            // same cycle the clock is disabled (the raw lock flop clears one
            // cycle later).
            `VSOC_REG_CLK_RST:      rd_mux = {15'd0, gated_access, 6'd0, rst_done,
                                              pll_lock & clk_en_r, 6'd0, 1'b0, clk_en_r};
            `VSOC_REG_CTRL:         rd_mux = {wdog_timeout, 14'd0, wdog_en, ctrl_run};
            `VSOC_REG_STATUS:       rd_mux = {20'd0, last_err, state, ctrl_run, halted,
                                              (state != S_IDLE), (state == S_IDLE)};
            `VSOC_REG_IRQ_STATUS:   rd_mux = {29'd0, irq_status};
            `VSOC_REG_IRQ_MASK:     rd_mux = {29'd0, irq_mask};
            `VSOC_REG_RING_BASE_LO: rd_mux = {ring_base[31:5], 5'd0};
            `VSOC_REG_RING_BASE_HI: rd_mux = ring_base[63:32];
            `VSOC_REG_RING_LEN:     rd_mux = {21'd0, ring_len};
            `VSOC_REG_TAIL_PTR:     rd_mux = {22'd0, tail};
            `VSOC_REG_HEAD_PTR:     rd_mux = {22'd0, head};
            `VSOC_REG_CRC_RESULT:   rd_mux = crc_result;
            `VSOC_REG_FAULT_INJ:    rd_mux = fault_inj;
            `VSOC_REG_SCRATCH:      rd_mux = scratch;
            `VSOC_REG_DONE_COUNT:   rd_mux = done_count;
            default:                rd_mux = 32'd0;
        endcase
    end

    always @(posedge clk) begin
        if (!rst_n) begin
            csr_rsp_valid <= 1'b0;
            csr_rsp_rdata <= 32'd0;
        end else begin
            csr_rsp_valid <= csr_req_valid;
            if (csr_rd)
                csr_rsp_rdata <= !aligned  ? 32'd0 :
                                 gated_hit ? 32'hFFFF_FFFF : rd_mux;
            else
                csr_rsp_rdata <= 32'd0;
        end
    end

    // =========================================================================
    // Engine: CSR writes, memory handshakes, descriptor FSM, watchdog
    // =========================================================================
    wire [20:0] wd_limit = {1'b0, wdog_timeout, 4'd0};
    wire        wd_fire  = wdog_en & (wdog_timeout != 16'd0) & ~err_mode &
                           (state != S_IDLE) & (state != S_ADV) &
                           (wd_cnt >= wd_limit) & ~rsp_fire & ~acc;

    wire len_bad = (d_len == 32'd0) | (d_len[1:0] != 2'b00) | (d_len > `VSOC_MAX_XFER);
    wire aln_bad = (d_src[1:0] != 2'b00) | (d_dst[1:0] != 2'b00);

    // issue a memory request (stall counter models a slow interconnect)
    task issue;
        input        w;
        input [63:0] ad;
        input [31:0] dt;
        begin
            mreq_valid <= 1'b1;
            mreq_write <= w;
            mreq_addr  <= ad;
            mreq_wdata <= dt;
            stall_cnt  <= fi_stall ? fi_stall_amt : 8'd0;
        end
    endtask

    // after an error: write the descriptor back if we own it, else just retire
    task fail;
        input [3:0] e;
        input       can_wb;
        begin
            err      <= e;
            err_mode <= 1'b1;
            if (can_wb) begin
                issue(1'b1, desc_addr + OFF_FLAGS, wb_flags(d_flags, e));
                state <= S_WB_FLAGS;
            end else begin
                state <= S_ADV;
            end
        end
    endtask

    always @(posedge clk) begin
        if (eng_rst) begin
            ctrl_run     <= 1'b0;
            wdog_en      <= 1'b0;
            wdog_timeout <= 16'd0;
            ring_base    <= 59'd0;
            ring_len     <= 11'd0;
            tail         <= 10'd0;
            head         <= 10'd0;
            crc_result   <= 32'd0;
            done_count   <= 32'd0;
            state        <= S_IDLE;
            halted       <= 1'b0;
            last_err     <= 4'd0;
            err          <= 4'd0;
            err_mode     <= 1'b0;
            desc_valid   <= 1'b0;
            fw           <= 3'd0;
            d_src        <= 64'd0;
            d_dst        <= 64'd0;
            d_len        <= 32'd0;
            d_flags      <= 32'd0;
            off          <= 17'd0;
            crc          <= 32'hFFFF_FFFF;
            dly_cnt      <= 12'd0;
            wd_cnt       <= 21'd0;
            mreq_valid   <= 1'b0;
            mreq_write   <= 1'b0;
            mreq_addr    <= 64'd0;
            mreq_wdata   <= 32'd0;
            stall_cnt    <= 8'd0;
            waiting      <= 1'b0;
        end else if (eng_ce) begin
            // ------------------------------------------------ CSR writes
            if (eng_wr) begin
                case (a)
                    `VSOC_REG_CTRL: begin
                        ctrl_run     <= wd[`VSOC_CTRL_RUN];
                        wdog_en      <= wd[`VSOC_CTRL_WDOG_EN];
                        wdog_timeout <= wd[31:16];
                        if (!wd[`VSOC_CTRL_RUN]) halted <= 1'b0;   // RUN=0 clears halt
                    end
                    `VSOC_REG_RING_BASE_LO: if (!ctrl_run) ring_base[31:5]  <= wd[31:5];
                    `VSOC_REG_RING_BASE_HI: if (!ctrl_run) ring_base[63:32] <= wd;
                    `VSOC_REG_RING_LEN: if (!ctrl_run) begin
                        ring_len <= wd[10:0];
                        head     <= 10'd0;                       // re-initialise ring
                        tail     <= 10'd0;
                    end
                    `VSOC_REG_TAIL_PTR: tail <= wd[9:0] & idx_mask;
                    default: ;
                endcase
            end

            // ------------------------------------------------ handshakes
            if (acc) begin
                mreq_valid <= 1'b0;
                waiting    <= 1'b1;
            end
            if (rsp_take)
                waiting <= 1'b0;
            if (mreq_valid && stall_cnt != 8'd0)
                stall_cnt <= stall_cnt - 8'd1;

            // ------------------------------------------------ watchdog counter
            if (state == S_IDLE)  wd_cnt <= 21'd0;
            else if (!err_mode && wd_cnt != 21'h1F_FFFF) wd_cnt <= wd_cnt + 21'd1;

            // ------------------------------------------------ descriptor FSM
            case (state)
                S_IDLE: begin
                    err        <= `VSOC_ERR_NONE;
                    err_mode   <= 1'b0;
                    desc_valid <= 1'b0;
                    if (ctrl_run && !halted && head != tail) begin
                        if (!ring_len_ok) begin
                            err      <= `VSOC_ERR_RING_CFG;
                            err_mode <= 1'b1;
                            state    <= S_ADV;
                        end else begin
                            fw    <= 3'd0;
                            issue(1'b0, desc_addr, 32'd0);
                            state <= S_FETCH;
                        end
                    end
                end

                S_FETCH: if (rsp_take) begin
                    if (rsp_err) begin
                        fail(`VSOC_ERR_BUS, 1'b0);
                    end else begin
                        case (fw)
                            3'd0: d_src[31:0]  <= mem_rsp_rdata;
                            3'd1: d_src[63:32] <= mem_rsp_rdata;
                            3'd2: d_dst[31:0]  <= mem_rsp_rdata;
                            3'd3: d_dst[63:32] <= mem_rsp_rdata;
                            3'd4: d_len        <= mem_rsp_rdata;
                            default: d_flags   <= mem_rsp_rdata;
                        endcase
                        if (fw == 3'd5) begin
                            state <= S_CHECK;
                        end else begin
                            fw <= fw + 3'd1;
                            issue(1'b0, desc_addr + {59'd0, (fw + 3'd1), 2'b00}, 32'd0);
                        end
                    end
                end

                S_CHECK: begin
                    if (!d_flags[`VSOC_DFLAG_OWN]) begin
                        // software never handed it over: do not touch it
                        fail(`VSOC_ERR_NOT_OWNED, 1'b0);
                    end else begin
                        desc_valid <= 1'b1;
                        if (aln_bad)      fail(`VSOC_ERR_ALIGN, 1'b1);
                        else if (len_bad) fail(`VSOC_ERR_LEN, 1'b1);
                        else begin
                            crc   <= 32'hFFFF_FFFF;
                            off   <= 17'd0;
                            issue(1'b0, d_src, 32'd0);
                            state <= S_RD;
                        end
                    end
                end

                S_RD: if (rsp_take) begin
                    if (rsp_err) fail(`VSOC_ERR_BUS, 1'b1);
                    else begin
                        crc   <= crc32_word(crc, mem_rsp_rdata);
                        issue(1'b1, d_dst + {47'd0, off}, mem_rsp_rdata);
                        state <= S_WR;
                    end
                end

                S_WR: if (rsp_take) begin
                    if (rsp_err) fail(`VSOC_ERR_BUS, 1'b1);
                    else if ({15'd0, off} + 32'd4 == d_len) begin
                        if (fi_delay && fi_delay_amt != 8'd0) begin
                            dly_cnt <= {fi_delay_amt, 4'd0};
                            state   <= S_DELAY;
                        end else begin
                            issue(1'b1, desc_addr + OFF_CRC, crc_out);
                            state <= S_WB_CRC;
                        end
                    end else begin
                        off   <= off + 17'd4;
                        issue(1'b0, d_src + {47'd0, off} + 64'd4, 32'd0);
                        state <= S_RD;
                    end
                end

                S_DELAY: begin
                    if (dly_cnt <= 12'd1) begin
                        issue(1'b1, desc_addr + OFF_CRC, crc_out);
                        state <= S_WB_CRC;
                    end
                    dly_cnt <= dly_cnt - 12'd1;
                end

                S_WB_CRC: if (rsp_take) begin
                    if (rsp_err) fail(`VSOC_ERR_BUS, 1'b1);
                    else begin
                        issue(1'b1, desc_addr + OFF_FLAGS, wb_flags(d_flags, `VSOC_ERR_NONE));
                        state <= S_WB_FLAGS;
                    end
                end

                S_WB_FLAGS: if (rsp_take) begin
                    if (rsp_err && err == `VSOC_ERR_NONE) err <= `VSOC_ERR_BUS;
                    state <= S_ADV;
                end

                S_DRAIN: if (rsp_take) begin
                    // outstanding response after a watchdog abort: discard it
                    if (desc_valid) begin
                        issue(1'b1, desc_addr + OFF_FLAGS, wb_flags(d_flags, err));
                        state <= S_WB_FLAGS;
                    end else begin
                        state <= S_ADV;
                    end
                end

                S_ADV: begin
                    if (err != `VSOC_ERR_RING_CFG)
                        head <= (head + 10'd1) & idx_mask;
                    if (err == `VSOC_ERR_NONE) begin
                        done_count <= done_count + 32'd1;
                        crc_result <= crc_out;
                    end else begin
                        halted <= 1'b1;
                    end
                    last_err <= err;
                    state    <= S_IDLE;
                end

                default: state <= S_IDLE;
            endcase

            // ------------------------------------------------ watchdog abort
            if (wd_fire) begin
                err      <= `VSOC_ERR_WDOG;
                err_mode <= 1'b1;
                if (waiting) begin
                    state <= S_DRAIN;
                end else begin
                    mreq_valid <= 1'b0;                 // withdraw un-issued request
                    stall_cnt  <= 8'd0;
                    if (desc_valid) begin
                        issue(1'b1, desc_addr + OFF_FLAGS, wb_flags(d_flags, `VSOC_ERR_WDOG));
                        state <= S_WB_FLAGS;
                    end else begin
                        state <= S_ADV;
                    end
                end
            end
        end
    end

    // =========================================================================
    // Protocol assertions (simulation only: -DVSOC_ASSERTIONS). Verilog-2005
    // form so Icarus and Verilator both run them; a violation prints and
    // stops the simulation, failing whatever test was running.
    // =========================================================================
`ifdef VSOC_ASSERTIONS
    always @(posedge clk) begin
        if (rst_n) begin
            // one outstanding memory transaction at most
            if (mem_req_valid && waiting) begin
                $display("ASSERTION FAILED %m: new memory request while one is outstanding");
                $stop;
            end
            // an MSI is only ever sent for an unmasked, pending status bit
            if (msi_req && !irq_level && !wr_irqmsk) begin
                $display("ASSERTION FAILED %m: msi_req with nothing pending");
                $stop;
            end
            // FSM only uses defined encodings
            if (state > S_DRAIN) begin
                $display("ASSERTION FAILED %m: illegal FSM state %0d", state);
                $stop;
            end
            // engine indices stay inside the ring
            if (ring_len_ok && ((head & ~idx_mask) != 10'd0 || (tail & ~idx_mask) != 10'd0)) begin
                $display("ASSERTION FAILED %m: head %0d / tail %0d outside ring of %0d", head, tail, ring_len);
                $stop;
            end
            // no engine-domain activity while its clock is gated
            if (!eng_ce && (mem_req_valid || mem_rsp_ready)) begin
                $display("ASSERTION FAILED %m: memory port active with engine clock gated");
                $stop;
            end
        end
    end
`endif

    // =========================================================================
    // Simulation scheduling hint: true while ticking the clock can change state.
    //
    // PLL settling is deliberately NOT included. In co-simulation there is no
    // time base shared by the guest and the RTL; a free-running simulator
    // would finish the PLL count between two consecutive guest writes on some
    // runs and not on others. Without this term the PLL counter advances one
    // cycle per bus access (and with any other activity), so "the driver
    // touched the block N accesses too early" behaves the same on every run.
    // Unit tests clock the design explicitly and are unaffected.
    // =========================================================================
    wire eng_has_work = (state != S_IDLE) | (ctrl_run & ~halted & (head != tail));
    assign busy = (eng_ce & eng_has_work) |
                  (eng_ce & (rst_cnt != 4'd0)) |
                  msi_req;

endmodule

`default_nettype wire
