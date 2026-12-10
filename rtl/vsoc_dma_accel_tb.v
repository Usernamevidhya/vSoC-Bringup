// =============================================================================
// vsoc_dma_accel_tb.v -- self-checking Verilog testbench (Icarus Verilog)
//
// A second, independent simulator run of the core features. It deliberately
// uses only plain Verilog-2005 so it also proves the RTL does not depend on
// Verilator-specific behaviour.
//
// Reference CRCs were computed with Python's zlib.crc32 (see comments), not
// with the RTL's own CRC function.
//
//   make -C rtl tb        -> prints "TB RESULT: PASS" or "TB RESULT: FAIL"
// =============================================================================
`timescale 1ns/1ps
`default_nettype none
`include "vsoc_dma_pkg.vh"

module vsoc_dma_accel_tb;

    reg clk = 1'b0;
    reg rst_n = 1'b0;
    always #5 clk = ~clk;   // 100 MHz nominal

    // CSR port
    reg         csr_req_valid = 1'b0;
    reg         csr_req_write = 1'b0;
    reg  [11:0] csr_req_addr  = 12'd0;
    reg  [31:0] csr_req_wdata = 32'd0;
    wire        csr_rsp_valid;
    wire [31:0] csr_rsp_rdata;

    // memory port
    wire        mem_req_valid;
    reg         mem_req_ready = 1'b1;
    wire        mem_req_write;
    wire [63:0] mem_req_addr;
    wire [31:0] mem_req_wdata;
    reg         mem_rsp_valid = 1'b0;
    wire        mem_rsp_ready;
    reg  [31:0] mem_rsp_rdata = 32'd0;
    reg         mem_rsp_err   = 1'b0;

    wire msi_req, irq_level, busy;

    vsoc_dma_accel dut (
        .clk(clk), .rst_n(rst_n),
        .csr_req_valid(csr_req_valid), .csr_req_write(csr_req_write),
        .csr_req_addr(csr_req_addr), .csr_req_wdata(csr_req_wdata),
        .csr_rsp_valid(csr_rsp_valid), .csr_rsp_rdata(csr_rsp_rdata),
        .mem_req_valid(mem_req_valid), .mem_req_ready(mem_req_ready),
        .mem_req_write(mem_req_write), .mem_req_addr(mem_req_addr),
        .mem_req_wdata(mem_req_wdata),
        .mem_rsp_valid(mem_rsp_valid), .mem_rsp_ready(mem_rsp_ready),
        .mem_rsp_rdata(mem_rsp_rdata), .mem_rsp_err(mem_rsp_err),
        .msi_req(msi_req), .irq_level(irq_level), .busy(busy)
    );

    // -------------------------------------------------------------------------
    // 256 KiB word-addressed memory at address 0; anything else -> bus error.
    // One cycle of latency, one transaction outstanding (matches the C++ bench).
    // -------------------------------------------------------------------------
    localparam MEM_WORDS = 65536;
    reg [31:0] mem [0:MEM_WORDS-1];
    reg        pend = 1'b0;
    reg        pend_w;
    reg [63:0] pend_a;
    reg [31:0] pend_d;

    always @(posedge clk) begin
        if (mem_rsp_valid && mem_rsp_ready) begin
            mem_rsp_valid <= 1'b0;
            pend          <= 1'b0;
        end
        if (mem_req_valid && mem_req_ready) begin
            pend   <= 1'b1;
            pend_w <= mem_req_write;
            pend_a <= mem_req_addr;
            pend_d <= mem_req_wdata;
        end
        if (pend && !mem_rsp_valid) begin
            mem_rsp_valid <= 1'b1;
            if (pend_a >= 64'd4 * MEM_WORDS) begin
                mem_rsp_err   <= 1'b1;
                mem_rsp_rdata <= 32'd0;
            end else begin
                mem_rsp_err <= 1'b0;
                if (pend_w) mem[pend_a[17:2]] <= pend_d;
                else        mem_rsp_rdata     <= mem[pend_a[17:2]];
            end
        end
    end
    always @(*) mem_req_ready = ~pend;

    integer msi_count = 0;
    always @(posedge clk) if (rst_n && msi_req) msi_count = msi_count + 1;

    // -------------------------------------------------------------------------
    // CSR tasks
    // -------------------------------------------------------------------------
    integer errors = 0;
    integer checks = 0;

    task csr_wr;
        input [11:0] a;
        input [31:0] d;
        begin
            @(negedge clk);
            csr_req_valid = 1'b1; csr_req_write = 1'b1; csr_req_addr = a; csr_req_wdata = d;
            @(negedge clk);
            csr_req_valid = 1'b0; csr_req_write = 1'b0;
        end
    endtask

    task csr_rd;
        input  [11:0] a;
        output [31:0] d;
        begin
            @(negedge clk);
            csr_req_valid = 1'b1; csr_req_write = 1'b0; csr_req_addr = a;
            @(negedge clk);
            csr_req_valid = 1'b0;
            if (!csr_rsp_valid) begin
                $display("  FAIL: no CSR response for 0x%03h", a);
                errors = errors + 1;
            end
            d = csr_rsp_rdata;
        end
    endtask

    task expect_reg;
        input [11:0] a;
        input [31:0] exp;
        input [8*40-1:0] what;
        reg   [31:0] got;
        begin
            csr_rd(a, got);
            checks = checks + 1;
            if (got !== exp) begin
                $display("  FAIL: %0s: reg 0x%03h = 0x%08h, expected 0x%08h", what, a, got, exp);
                errors = errors + 1;
            end
        end
    endtask

    task expect_val;
        input [31:0] got;
        input [31:0] exp;
        input [8*40-1:0] what;
        begin
            checks = checks + 1;
            if (got !== exp) begin
                $display("  FAIL: %0s: 0x%08h, expected 0x%08h", what, got, exp);
                errors = errors + 1;
            end
        end
    endtask

    task wait_reg;
        input [11:0] a;
        input [31:0] mask;
        input [31:0] val;
        integer n;
        reg [31:0] r;
        begin
            n = 0;
            r = 32'd0;
            csr_rd(a, r);
            while (((r & mask) !== val) && n < 5000) begin
                csr_rd(a, r);
                n = n + 1;
            end
            if (n >= 5000) begin
                $display("  FAIL: timeout waiting for reg 0x%03h", a);
                errors = errors + 1;
            end
        end
    endtask

    task put_desc;
        input [31:0] ring;
        input [31:0] idx;
        input [31:0] src;
        input [31:0] dst;
        input [31:0] len;
        input [31:0] flags;
        reg   [31:0] w;
        begin
            w = (ring + idx * 32) >> 2;
            mem[w + 0] = src; mem[w + 1] = 32'd0;
            mem[w + 2] = dst; mem[w + 3] = 32'd0;
            mem[w + 4] = len; mem[w + 5] = flags;
            mem[w + 6] = 32'd0; mem[w + 7] = 32'd0;
        end
    endtask

    // -------------------------------------------------------------------------
    integer i;
    reg [31:0] r;
    reg [7:0]  b0, b1, b2, b3;
    reg        data_ok;

    initial begin
        $dumpfile("waveforms/tb_icarus.vcd");
        $dumpvars(0, vsoc_dma_accel_tb);
        for (i = 0; i < MEM_WORDS; i = i + 1) mem[i] = 32'd0;

        repeat (4) @(posedge clk);
        rst_n = 1'b1;

        // ---------------------------------------------------- 1. reset values
        $display("[1] reset values");
        expect_reg(`VSOC_REG_ID_VER,     `VSOC_ID_VER_VALUE, "ID_VER");
        expect_reg(`VSOC_REG_CLK_RST,    32'h0,             "CLK_RST");
        expect_reg(`VSOC_REG_IRQ_MASK,   32'h7,             "IRQ_MASK");
        expect_reg(`VSOC_REG_IRQ_STATUS, 32'h0,             "IRQ_STATUS");

        // ---------------------------------------------------- 2. gated access
        $display("[2] gated engine access");
        expect_reg(`VSOC_REG_CTRL, 32'hFFFF_FFFF, "CTRL before bring-up");
        expect_reg(`VSOC_REG_CLK_RST, 32'h0001_0000, "GATED_ACCESS sticky");

        // ---------------------------------------------------- 3. scratch
        $display("[3] scratch register");
        csr_wr(`VSOC_REG_SCRATCH, 32'hA5A5_5A5A);
        expect_reg(`VSOC_REG_SCRATCH, 32'hA5A5_5A5A, "SCRATCH");

        // ---------------------------------------------------- 4. bring-up
        $display("[4] clock + reset bring-up");
        csr_wr(`VSOC_REG_CLK_RST, 32'h0001_0001);           // CLK_EN, clear GATED
        wait_reg(`VSOC_REG_CLK_RST, 32'h100, 32'h100);       // PLL_LOCK
        csr_wr(`VSOC_REG_CLK_RST, 32'h0000_0003);           // CLK_EN | SOFT_RST
        wait_reg(`VSOC_REG_CLK_RST, 32'h200, 32'h200);       // RST_DONE
        expect_reg(`VSOC_REG_STATUS, 32'h1, "STATUS idle");

        // ---------------------------------------------------- 5. DMA + CRC
        $display("[5] single descriptor DMA, 64 bytes");
        // source pattern byte[i] = (7*i + 3) & 0xFF at 0x1000
        for (i = 0; i < 16; i = i + 1) begin
            b0 = 7 * (4 * i) + 3;     b1 = 7 * (4 * i + 1) + 3;
            b2 = 7 * (4 * i + 2) + 3; b3 = 7 * (4 * i + 3) + 3;
            mem[(32'h1000 >> 2) + i] = {b3, b2, b1, b0};
        end
        put_desc(32'h0100, 0, 32'h1000, 32'h2000, 64, 32'h3);   // OWN | IOC
        csr_wr(`VSOC_REG_RING_BASE_LO, 32'h0100);
        csr_wr(`VSOC_REG_RING_BASE_HI, 32'h0);
        csr_wr(`VSOC_REG_RING_LEN, 4);
        csr_wr(`VSOC_REG_IRQ_MASK, 32'h0);
        csr_wr(`VSOC_REG_CTRL, 32'h1);
        csr_wr(`VSOC_REG_TAIL_PTR, 1);
        wait_reg(`VSOC_REG_HEAD_PTR, 32'hFFFF_FFFF, 32'd1);
        data_ok = 1'b1;
        for (i = 0; i < 16; i = i + 1)
            if (mem[(32'h2000 >> 2) + i] !== mem[(32'h1000 >> 2) + i]) data_ok = 1'b0;
        expect_val({31'd0, data_ok}, 32'd1, "destination data");
        // zlib.crc32(bytes((7*i+3)&0xFF for i in range(64))) = 0xCBD9ECF0
        expect_val(mem[(32'h0100 >> 2) + 6], 32'hCBD9_ECF0, "descriptor CRC field");
        expect_reg(`VSOC_REG_CRC_RESULT, 32'hCBD9_ECF0, "CRC_RESULT");
        expect_val(mem[(32'h0100 >> 2) + 5], 32'h6, "flags DONE|IOC, OWN clear");
        expect_reg(`VSOC_REG_DONE_COUNT, 32'd1, "DONE_COUNT");
        expect_reg(`VSOC_REG_IRQ_STATUS, 32'h1, "IRQ_STATUS.DONE");
        expect_val(msi_count, 32'd1, "MSI count");

        // ---------------------------------------------------- 6. W1C
        $display("[6] W1C acknowledge");
        csr_wr(`VSOC_REG_IRQ_STATUS, 32'h1);
        expect_reg(`VSOC_REG_IRQ_STATUS, 32'h0, "IRQ_STATUS after W1C");
        expect_val({31'd0, irq_level}, 32'd0, "irq_level after W1C");

        // ---------------------------------------------------- 7. second DMA, 256 B
        $display("[7] second descriptor, 256 bytes, ring index 1");
        for (i = 0; i < 64; i = i + 1) begin
            b0 = 13 * (4 * i) + 1;     b1 = 13 * (4 * i + 1) + 1;
            b2 = 13 * (4 * i + 2) + 1; b3 = 13 * (4 * i + 3) + 1;
            mem[(32'h3000 >> 2) + i] = {b3, b2, b1, b0};
        end
        put_desc(32'h0100, 1, 32'h3000, 32'h4000, 256, 32'h3);
        csr_wr(`VSOC_REG_TAIL_PTR, 2);
        wait_reg(`VSOC_REG_HEAD_PTR, 32'hFFFF_FFFF, 32'd2);
        // zlib.crc32(bytes((13*i+1)&0xFF for i in range(256))) = 0xA4EAD1C8
        expect_val(mem[(32'h0100 >> 2) + 8 + 6], 32'hA4EA_D1C8, "descriptor 1 CRC");
        expect_reg(`VSOC_REG_IRQ_STATUS, 32'h1, "IRQ_STATUS.DONE (desc 1)");
        csr_wr(`VSOC_REG_IRQ_STATUS, 32'h1);                    // acknowledge, as a driver would

        // ---------------------------------------------------- 8. ownership error
        $display("[8] descriptor without OWN");
        put_desc(32'h0100, 2, 32'h1000, 32'h5000, 64, 32'h2);   // IOC only
        csr_wr(`VSOC_REG_TAIL_PTR, 3);
        wait_reg(`VSOC_REG_HEAD_PTR, 32'hFFFF_FFFF, 32'd3);
        csr_rd(`VSOC_REG_STATUS, r);
        expect_val({28'd0, r[11:8]}, 32'd1, "STATUS error = NOT_OWNED");
        expect_val({31'd0, r[2]}, 32'd1, "STATUS halted");
        expect_reg(`VSOC_REG_IRQ_STATUS, 32'h2, "IRQ_STATUS.ERR");
        expect_val(mem[(32'h0100 >> 2) + 16 + 5], 32'h2, "descriptor not written back");

        // ---------------------------------------------------- result
        repeat (10) @(posedge clk);
        if (errors == 0) $display("TB RESULT: PASS (%0d checks)", checks);
        else             $display("TB RESULT: FAIL (%0d of %0d checks failed)", errors, checks);
        $finish;
    end

    initial begin
        #2_000_000;
        $display("TB RESULT: FAIL (global timeout)");
        $finish;
    end

endmodule

`default_nettype wire
