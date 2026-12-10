/* SPDX-License-Identifier: MIT */
/*
 * vsoc_regs.h -- register map of the vSoC DMA/CRC accelerator, C view.
 *
 * Shared by the Verilator testbench, the QEMU device model, the Linux driver
 * and the user-space tool. Mirrors rtl/vsoc_dma_pkg.vh; the regression test
 * tests/rtl/test_header_sync.py fails if the two ever disagree.
 *
 * Kernel code includes it as well, so it uses only fixed-width types that
 * exist in both environments.
 */
#ifndef VSOC_REGS_H
#define VSOC_REGS_H

#define VSOC_PCI_VENDOR_ID      0x1234
#define VSOC_PCI_DEVICE_ID      0x5643
#define VSOC_PCI_REVISION       0x01
#define VSOC_BAR0_SIZE          0x1000

#define VSOC_ID_VER_VALUE       0x56430100u

/* register offsets */
#define VSOC_REG_ID_VER         0x000
#define VSOC_REG_CLK_RST        0x004
#define VSOC_REG_CTRL           0x008
#define VSOC_REG_STATUS         0x00C
#define VSOC_REG_IRQ_STATUS     0x010
#define VSOC_REG_IRQ_MASK       0x014
#define VSOC_REG_RING_BASE_LO   0x018
#define VSOC_REG_RING_BASE_HI   0x01C
#define VSOC_REG_RING_LEN       0x020
#define VSOC_REG_TAIL_PTR       0x024
#define VSOC_REG_HEAD_PTR       0x028
#define VSOC_REG_CRC_RESULT     0x02C
#define VSOC_REG_FAULT_INJ      0x030
#define VSOC_REG_SCRATCH        0x034
#define VSOC_REG_DONE_COUNT     0x038
#define VSOC_REG_LAST           VSOC_REG_DONE_COUNT

/* CLK_RST */
#define VSOC_CLKRST_CLK_EN      (1u << 0)
#define VSOC_CLKRST_SOFT_RST    (1u << 1)
#define VSOC_CLKRST_PLL_LOCK    (1u << 8)
#define VSOC_CLKRST_RST_DONE    (1u << 9)
#define VSOC_CLKRST_GATED       (1u << 16)

/* CTRL */
#define VSOC_CTRL_RUN           (1u << 0)
#define VSOC_CTRL_WDOG_EN       (1u << 1)
#define VSOC_CTRL_WDOG_SHIFT    16

/* STATUS */
#define VSOC_STATUS_IDLE        (1u << 0)
#define VSOC_STATUS_BUSY        (1u << 1)
#define VSOC_STATUS_HALTED      (1u << 2)
#define VSOC_STATUS_RUN         (1u << 3)
#define VSOC_STATUS_STATE(s)    (((s) >> 4) & 0xF)
#define VSOC_STATUS_ERR(s)      (((s) >> 8) & 0xF)

/* IRQ_STATUS / IRQ_MASK */
#define VSOC_IRQ_DONE           (1u << 0)
#define VSOC_IRQ_ERR            (1u << 1)
#define VSOC_IRQ_WDOG           (1u << 2)
#define VSOC_IRQ_ALL            0x7u

/* FAULT_INJ */
#define VSOC_FI_CLKGATE_FORCE   (1u << 0)
#define VSOC_FI_DELAY_DONE      (1u << 1)
#define VSOC_FI_CRC_CORRUPT     (1u << 2)
#define VSOC_FI_DROP_IRQ        (1u << 3)
#define VSOC_FI_BUS_STALL       (1u << 4)
#define VSOC_FI_DELAY_SHIFT     8
#define VSOC_FI_STALL_SHIFT     16
#define VSOC_FI_WRITABLE_MASK   0x00FFFF1Fu

/* descriptor layout (32 bytes, little-endian) */
#define VSOC_DESC_SRC_LO        0x00
#define VSOC_DESC_SRC_HI        0x04
#define VSOC_DESC_DST_LO        0x08
#define VSOC_DESC_DST_HI        0x0C
#define VSOC_DESC_LEN           0x10
#define VSOC_DESC_FLAGS         0x14
#define VSOC_DESC_CRC           0x18
#define VSOC_DESC_SIZE          32

#define VSOC_DFLAG_OWN          (1u << 0)
#define VSOC_DFLAG_IOC          (1u << 1)
#define VSOC_DFLAG_DONE         (1u << 2)
#define VSOC_DFLAG_ERR(f)       (((f) >> 4) & 0xF)

#define VSOC_MAX_XFER           65536u
#define VSOC_RING_MIN           2
#define VSOC_RING_MAX           1024

/* error codes (descriptor flags[7:4], STATUS[11:8]) */
#define VSOC_ERR_NONE           0
#define VSOC_ERR_NOT_OWNED      1
#define VSOC_ERR_ALIGN          2
#define VSOC_ERR_LEN            3
#define VSOC_ERR_BUS            4
#define VSOC_ERR_WDOG           5
#define VSOC_ERR_RING_CFG       6

/* modelled timing (engine cycles) */
#define VSOC_PLL_LOCK_CYCLES    16
#define VSOC_SOFT_RST_CYCLES    8

#endif /* VSOC_REGS_H */
