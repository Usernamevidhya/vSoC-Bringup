// =============================================================================
// vsoc_dma_pkg.vh -- shared definitions for the vSoC DMA/CRC accelerator
//
// Single source of truth for register offsets and bit positions on the RTL
// side. The C header driver/vsoc_regs.h mirrors these values; the test
// tests/rtl/test_header_sync.py checks that the two never drift apart.
// =============================================================================
`ifndef VSOC_DMA_PKG_VH
`define VSOC_DMA_PKG_VH

// ---------------------------------------------------------------- identity
`define VSOC_ID_VER_VALUE      32'h5643_0100   // "VC", v1.0

// ------------------------------------------------- register offsets (BAR0)
`define VSOC_REG_ID_VER        12'h000  // AON  RO
`define VSOC_REG_CLK_RST       12'h004  // AON  mixed
`define VSOC_REG_CTRL          12'h008  // ENG  RW
`define VSOC_REG_STATUS        12'h00C  // ENG  RO
`define VSOC_REG_IRQ_STATUS    12'h010  // AON  W1C
`define VSOC_REG_IRQ_MASK      12'h014  // AON  RW (1 = masked)
`define VSOC_REG_RING_BASE_LO  12'h018  // ENG  RW while RUN=0
`define VSOC_REG_RING_BASE_HI  12'h01C  // ENG  RW while RUN=0
`define VSOC_REG_RING_LEN      12'h020  // ENG  RW while RUN=0
`define VSOC_REG_TAIL_PTR      12'h024  // ENG  RW (doorbell)
`define VSOC_REG_HEAD_PTR      12'h028  // ENG  RO
`define VSOC_REG_CRC_RESULT    12'h02C  // ENG  RO
`define VSOC_REG_FAULT_INJ     12'h030  // AON  RW
`define VSOC_REG_SCRATCH       12'h034  // AON  RW
`define VSOC_REG_DONE_COUNT    12'h038  // ENG  RO

// ------------------------------------------------------- CLK_RST (0x04)
`define VSOC_CLKRST_CLK_EN     0   // RW
`define VSOC_CLKRST_SOFT_RST   1   // W1S, self-clearing (reads 0)
`define VSOC_CLKRST_PLL_LOCK   8   // RO
`define VSOC_CLKRST_RST_DONE   9   // RO
`define VSOC_CLKRST_GATED      16  // W1C, sticky

// ------------------------------------------------------------- CTRL (0x08)
`define VSOC_CTRL_RUN          0
`define VSOC_CTRL_WDOG_EN      1
// [31:16] WDOG_TIMEOUT, units of 16 engine cycles

// ----------------------------------------------------------- STATUS (0x0C)
`define VSOC_STATUS_IDLE       0
`define VSOC_STATUS_BUSY       1
`define VSOC_STATUS_HALTED     2
`define VSOC_STATUS_RUN        3
// [7:4] engine FSM state, [11:8] error code of the last processed descriptor

// --------------------------------------------- IRQ_STATUS / IRQ_MASK bits
`define VSOC_IRQ_DONE          0
`define VSOC_IRQ_ERR           1
`define VSOC_IRQ_WDOG          2
`define VSOC_IRQ_ALL           3'b111

// -------------------------------------------------------- FAULT_INJ (0x30)
`define VSOC_FI_CLKGATE_FORCE  0
`define VSOC_FI_DELAY_DONE     1
`define VSOC_FI_CRC_CORRUPT    2
`define VSOC_FI_DROP_IRQ       3
`define VSOC_FI_BUS_STALL      4
// [15:8] DELAY (x16 cycles), [23:16] STALL (cycles)
`define VSOC_FI_WRITABLE_MASK  32'h00FF_FF1F

// ------------------------------------------------- descriptor (32 bytes)
`define VSOC_DESC_SRC_LO       5'h00
`define VSOC_DESC_SRC_HI       5'h04
`define VSOC_DESC_DST_LO       5'h08
`define VSOC_DESC_DST_HI       5'h0C
`define VSOC_DESC_LEN          5'h10
`define VSOC_DESC_FLAGS        5'h14
`define VSOC_DESC_CRC          5'h18
`define VSOC_DESC_SIZE         32

`define VSOC_DFLAG_OWN         0   // 1 = owned by hardware
`define VSOC_DFLAG_IOC         1   // interrupt on completion
`define VSOC_DFLAG_DONE        2   // set by hardware on write-back
// [7:4] error code

`define VSOC_MAX_XFER          32'd65536

// ------------------------------------------------------------ error codes
`define VSOC_ERR_NONE          4'd0
`define VSOC_ERR_NOT_OWNED     4'd1
`define VSOC_ERR_ALIGN         4'd2
`define VSOC_ERR_LEN           4'd3
`define VSOC_ERR_BUS           4'd4
`define VSOC_ERR_WDOG          4'd5
`define VSOC_ERR_RING_CFG      4'd6

`endif
