/* SPDX-License-Identifier: MIT */
/*
 * vsoc_bridge_proto.h -- wire protocol between QEMU (hw/misc/vsoc_pci.c)
 * and the Verilator co-simulation server (sim/vsoc_bridge.cpp).
 *
 * Transport: one UNIX stream socket path, two connections from QEMU.
 *
 *   MMIO channel  (QEMU -> sim, strictly request/reply, issued by vCPU threads)
 *       MMIO_READ  addr          -> REPLY data
 *       MMIO_WRITE addr,data     -> REPLY
 *       RESET                    -> REPLY
 *
 *   EVENT channel (sim -> QEMU, serviced by QEMU's main loop)
 *       DMA_READ   addr          -> REPLY data,status
 *       DMA_WRITE  addr,data     -> REPLY status
 *       IRQ_MSI    vector        (no reply)
 *       IRQ_LEVEL  level         (no reply, INTx when MSI is disabled)
 *
 * Deadlock rule: a vCPU blocked in MMIO_READ holds QEMU's big lock, and the
 * main loop needs that lock to answer DMA requests. The simulator therefore
 * keeps answering MMIO while one of its own DMA requests is outstanding.
 *
 * All fields are little-endian; both ends run on the same host, and the
 * struct has a fixed 32-byte layout checked with static assertions.
 */
#ifndef VSOC_BRIDGE_PROTO_H
#define VSOC_BRIDGE_PROTO_H

#include <stdint.h>

#define VSOC_BRIDGE_MAGIC     0x56534F43u   /* "VSOC" */
#define VSOC_BRIDGE_VERSION   1u

enum vsoc_msg_type {
    VB_HELLO       = 1,    /* QEMU -> sim, first message on each connection */
    VB_MMIO_READ   = 2,
    VB_MMIO_WRITE  = 3,
    VB_RESET       = 4,
    VB_DMA_READ    = 5,
    VB_DMA_WRITE   = 6,
    VB_IRQ_MSI     = 7,
    VB_IRQ_LEVEL   = 8,
    VB_REPLY       = 9,
};

enum vsoc_channel_role {
    VB_ROLE_MMIO  = 1,
    VB_ROLE_EVENT = 2,
};

/* status values in replies to DMA requests */
#define VB_STATUS_OK       0u
#define VB_STATUS_BUS_ERR  1u

struct vsoc_msg {
    uint32_t type;      /* enum vsoc_msg_type */
    uint32_t seq;       /* request sequence number, echoed in the reply */
    uint64_t addr;      /* BAR offset (MMIO) or bus address (DMA) */
    uint32_t data;
    uint32_t status;
    uint64_t cycle;     /* simulator cycle count when the message was sent */
};

#ifdef __cplusplus
static_assert(sizeof(struct vsoc_msg) == 32, "vsoc_msg layout");
#else
_Static_assert(sizeof(struct vsoc_msg) == 32, "vsoc_msg layout");
#endif

#endif /* VSOC_BRIDGE_PROTO_H */
