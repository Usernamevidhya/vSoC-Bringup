/* SPDX-License-Identifier: MIT */
/*
 * vsoc_uapi.h -- user/kernel interface of the vsoc_pcie driver (/dev/vsoc0).
 *
 * All structures use fixed-width types and explicit padding so that the
 * layout is identical for every ABI; sizes are checked at compile time on
 * both sides.
 */
#ifndef VSOC_UAPI_H
#define VSOC_UAPI_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
typedef uint32_t __u32;
typedef uint64_t __u64;
#endif

#define VSOC_UAPI_VERSION   1
#define VSOC_NUM_REGS       16          /* 0x00 .. 0x3C */

/* VSOC_IOC_INFO */
struct vsoc_info {
	__u32 uapi_version;
	__u32 id_ver;           /* VSOC_ID_VER register */
	__u32 ring_len;         /* descriptors in the ring */
	__u32 irq_mode;         /* 1 = MSI, 2 = INTx */
	__u32 dma_mask_bits;    /* 64 or 32 */
	__u32 bar0_size;
	__u32 fault_lab;        /* active driver fault-lab scenario (0 = none) */
	__u32 max_xfer;
	__u64 bar0_phys;
	__u64 ring_dma;         /* bus address of the descriptor ring */
};

/* VSOC_IOC_REGS: register snapshot, taken with the engine clock held on */
struct vsoc_regs {
	__u32 r[VSOC_NUM_REGS];
};

/* VSOC_IOC_XFER: copy src -> dst through the engine (synchronous) */
struct vsoc_xfer {
	__u64 src;              /* in:  user pointer */
	__u64 dst;              /* in:  user pointer */
	__u32 len;              /* in:  bytes, multiple of 4, 4..65536 */
	__u32 flags;            /* in:  must be 0 */
	__u32 crc;              /* out: CRC-32 computed by the hardware */
	__u32 sw_crc;           /* out: CRC-32 of the data the CPU received */
	__u32 hw_err;           /* out: descriptor error code (0 = ok) */
	__u32 pad;
	__u64 latency_ns;       /* out: doorbell -> interrupt (emulated time) */
};

/* VSOC_IOC_BATCH: many back-to-back descriptors with kernel test patterns */
struct vsoc_batch {
	__u32 count;            /* in:  descriptors to submit at once (1..ring_len-1) */
	__u32 len;              /* in:  bytes per descriptor */
	__u32 seed;             /* in:  pattern seed */
	__u32 timeout_ms;       /* in:  per-batch timeout (0 = 2000) */
	__u32 completed;        /* out: descriptors completed */
	__u32 data_ok;          /* out: descriptors whose data and CRC checked out */
	__u32 hw_errors;        /* out: descriptors with a hardware error code */
	__u32 timed_out;        /* out: descriptors never reported complete */
	__u64 elapsed_ns;       /* out */
};

/* VSOC_IOC_STATS */
struct vsoc_stats {
	__u64 transfers;
	__u64 bytes;
	__u64 irqs;
	__u64 spurious_irqs;
	__u64 errors;           /* descriptors completed with a hardware error */
	__u64 timeouts;         /* requests that needed engine recovery */
	__u64 recoveries;
	__u64 lat_min_ns;
	__u64 lat_max_ns;
	__u64 lat_avg_ns;
	__u64 lat_samples;
	__u64 runtime_suspends; /* engine clock gated by runtime PM */
	__u64 runtime_resumes;
	__u64 gated_accesses;   /* CLK_RST.GATED_ACCESS observed set */
};

/* read(): one record per completed descriptor */
struct vsoc_event {
	__u32 seq;
	__u32 len;
	__u32 crc;
	__u32 hw_err;
	__u64 latency_ns;
	__u64 timestamp_ns;     /* CLOCK_MONOTONIC */
};

#define VSOC_IOC_MAGIC        'V'
#define VSOC_IOC_INFO         _IOR(VSOC_IOC_MAGIC, 0x01, struct vsoc_info)
#define VSOC_IOC_REGS         _IOR(VSOC_IOC_MAGIC, 0x02, struct vsoc_regs)
#define VSOC_IOC_XFER         _IOWR(VSOC_IOC_MAGIC, 0x03, struct vsoc_xfer)
#define VSOC_IOC_BATCH        _IOWR(VSOC_IOC_MAGIC, 0x04, struct vsoc_batch)
#define VSOC_IOC_STATS        _IOR(VSOC_IOC_MAGIC, 0x05, struct vsoc_stats)
#define VSOC_IOC_SET_FAULT    _IOW(VSOC_IOC_MAGIC, 0x06, __u32)  /* FAULT_INJ register */
#define VSOC_IOC_RESET_STATS  _IO(VSOC_IOC_MAGIC, 0x07)

/* driver fault-lab scenarios (module parameter fault_lab=) */
#define VSOC_FL_NONE          0
#define VSOC_FL_CLK_SEQ       1   /* scenario 1a: reset requested before PLL lock, no read-back */
#define VSOC_FL_DMA_SYNC      2   /* scenario 2: wrong-direction sync before reading payload */
#define VSOC_FL_IRQ_ACK       3   /* scenario 3: ack-all after processing, no drain loop */
#define VSOC_FL_RPM           4   /* scenario 1b: register dump without a runtime-PM reference */

#endif /* VSOC_UAPI_H */
