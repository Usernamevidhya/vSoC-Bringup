// SPDX-License-Identifier: GPL-2.0
/*
 * vsoc_pcie.c -- Linux driver for the vSoC-Bringup DMA/CRC accelerator
 *
 * The device is a PCIe endpoint (vendor 0x1234, device 0x5643) whose
 * registers and DMA engine are implemented in Verilog (rtl/vsoc_dma_accel.v)
 * and co-simulated with QEMU. This driver is written as it would be for
 * real silicon:
 *
 *   probe        BAR0 mapping, ID check, DMA mask, clock/reset bring-up,
 *                coherent descriptor ring, MSI (INTx fallback), char device,
 *                debugfs, runtime PM (engine clock gated while idle)
 *   data path    streaming DMA mappings for payload buffers, dma_wmb()
 *                before handing a descriptor to the device, doorbell via
 *                writel(), completion reclaim with dma_rmb()
 *   interrupts   hardirq acknowledges exactly the bits it read; the IRQ
 *                thread drains every completed descriptor
 *   recovery     on timeout: stop, wait for idle, reclaim, soft reset
 *
 * Module parameters:
 *   ring_len=N    descriptors in the ring (power of two, 2..1024, default 64)
 *   force_intx=1  do not use MSI
 *   fault_lab=N   enable one deliberately wrong code path (docs/fault-lab):
 *                 1 = engine reset requested before its clock is stable,
 *                 2 = wrong-direction DMA sync before reading the payload,
 *                 3 = interrupt acknowledged after processing, no drain loop,
 *                 4 = register dump without a runtime-PM reference
 *
 * Copyright (c) 2026 Vidhyashree K Shetty
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/crc32.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/kfifo.h>
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/poll.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#ifdef CONFIG_ARM64
#include <asm/sysreg.h>
#endif

#include "vsoc_regs.h"
#include "vsoc_uapi.h"

#define CREATE_TRACE_POINTS
#include "vsoc_trace.h"

#define DRV_NAME            "vsoc_pcie"
#define VSOC_MAX_DEVS       4
#define VSOC_AUTOSUSPEND_MS 50
#define VSOC_XFER_TIMEOUT   2000            /* ms */
#define VSOC_EVENT_FIFO     256             /* power of two */
#define VSOC_WDOG_TIMEOUT   0xFFFF          /* x16 engine cycles */

static unsigned int ring_len = 64;
module_param(ring_len, uint, 0444);
MODULE_PARM_DESC(ring_len, "descriptor ring entries (power of two, 2..1024)");

static bool force_intx;
module_param(force_intx, bool, 0444);
MODULE_PARM_DESC(force_intx, "use INTx instead of MSI");

static unsigned int irq_thread_work_us;
module_param(irq_thread_work_us, uint, 0644);
MODULE_PARM_DESC(irq_thread_work_us,
		 "simulated extra work (us) in the IRQ thread after draining the ring; "
		 "fault-lab race-window amplifier, applies to correct and faulty drivers alike");

static unsigned int fault_lab;
module_param(fault_lab, uint, 0444);
MODULE_PARM_DESC(fault_lab, "fault-lab scenario: 0=off 1=clock/reset sequencing 2=DMA sync 3=IRQ ack race 4=runtime-PM reference");

/* hardware descriptor, little-endian, 32 bytes (docs/ARCHITECTURE.md 4.1) */
struct vsoc_desc {
	__le64 src;
	__le64 dst;
	__le32 len;
	__le32 flags;
	__le32 crc;
	__le32 rsvd;
};
static_assert(sizeof(struct vsoc_desc) == VSOC_DESC_SIZE);

/* one in-flight descriptor, owned by the submitting task */
struct vsoc_req {
	struct completion done;
	u32 seq;
	u32 len;
	u32 crc;
	u32 hw_err;
	u64 latency_ns;
	ktime_t t_submit;
	bool completed;         /* reclaimed from the ring (vd->lock) */
	bool aborted;           /* given back by recovery (vd->lock) */
	bool leak;              /* device may still access the buffers: never free them */
};

/* a payload buffer pair and its streaming DMA mappings */
struct vsoc_buf {
	void *src, *dst;
	dma_addr_t src_dma, dst_dma;
	u32 len;
	struct vsoc_req rq;
};

struct vsoc_dev {
	struct kref ref;                /* last close or remove frees it */
	struct pci_dev *pdev;
	struct device *dev;
	void __iomem *regs;
	bool msi;
	bool gone;                      /* device removed; fops return -ENODEV */

	struct vsoc_desc *ring;         /* coherent: shared continuously with the device */
	dma_addr_t ring_dma;
	size_t ring_bytes;
	u32 ring_len, mask;
	u32 tail;                       /* next slot software fills */
	u32 clean;                      /* next slot software reclaims */
	struct vsoc_req **slot_req;
	u32 seq;
	bool recovering;

	spinlock_t lock;                /* ring indices, slot_req, stats, events */
	struct mutex recover_lock;
	wait_queue_head_t space_wq;
	wait_queue_head_t event_wq;
	DECLARE_KFIFO(events, struct vsoc_event, VSOC_EVENT_FIFO);

	atomic_t irq_bits;              /* status bits handed from hardirq to thread */
	ktime_t t_last_irq;
	atomic64_t n_irqs, n_spurious;
	struct vsoc_stats st;           /* other counters, under lock */
	u64 lat_sum;

	int minor;
	dev_t devt;
	struct cdev cdev;
	struct device *chrdev;
	struct dentry *dbg;
};

static dev_t vsoc_devt_base;
static struct class *vsoc_class;
static DEFINE_IDA(vsoc_ida);

static inline u32 rd(struct vsoc_dev *vd, u32 off)
{
	return readl(vd->regs + off);
}

static inline void wr(struct vsoc_dev *vd, u32 off, u32 v)
{
	writel(v, vd->regs + off);
}

static void vsoc_free(struct kref *ref)
{
	struct vsoc_dev *vd = container_of(ref, struct vsoc_dev, ref);

	kfree(vd->slot_req);
	kfree(vd);
}

/* ------------------------------------------------------------------------ */
/* clock / reset bring-up                                                   */
/* ------------------------------------------------------------------------ */

/*
 * The engine domain only accepts register accesses once its clock is
 * running (PLL_LOCK) and it has been through a soft reset (RST_DONE).
 * Writes issued earlier are silently dropped by the hardware and set the
 * sticky CLK_RST.GATED_ACCESS flag.
 */
static int vsoc_hw_bringup(struct vsoc_dev *vd)
{
	u32 v;
	int ret;

	wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN);

	if (fault_lab == VSOC_FL_CLK_SEQ) {
		/* FAULT LAB 1 (wrong): request reset before the clock is stable */
		wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST);
		return 0;
	}

	ret = readl_poll_timeout(vd->regs + VSOC_REG_CLK_RST, v,
				 v & VSOC_CLKRST_PLL_LOCK, 10, 100000);
	if (ret) {
		dev_err(vd->dev, "engine clock did not lock (CLK_RST=0x%08x)\n", v);
		return ret;
	}
	/* reset the engine and clear any stale GATED_ACCESS flag (W1C) */
	wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST | VSOC_CLKRST_GATED);
	ret = readl_poll_timeout(vd->regs + VSOC_REG_CLK_RST, v,
				 v & VSOC_CLKRST_RST_DONE, 10, 100000);
	if (ret) {
		dev_err(vd->dev, "engine reset did not complete (CLK_RST=0x%08x)\n", v);
		return ret;
	}
	return 0;
}

static int vsoc_hw_program_ring(struct vsoc_dev *vd)
{
	u32 v;

	wr(vd, VSOC_REG_CTRL, 0);
	wr(vd, VSOC_REG_RING_BASE_LO, lower_32_bits(vd->ring_dma));
	wr(vd, VSOC_REG_RING_BASE_HI, upper_32_bits(vd->ring_dma));
	wr(vd, VSOC_REG_RING_LEN, vd->ring_len);

	if (fault_lab != VSOC_FL_CLK_SEQ) {
		/* read back: catches writes dropped by a not-ready engine */
		v = rd(vd, VSOC_REG_RING_LEN);
		if (v != vd->ring_len) {
			dev_err(vd->dev, "ring programming did not stick (RING_LEN=0x%08x, CLK_RST=0x%08x)\n",
				v, rd(vd, VSOC_REG_CLK_RST));
			return -EIO;
		}
	}
	wr(vd, VSOC_REG_IRQ_STATUS, VSOC_IRQ_ALL);
	wr(vd, VSOC_REG_IRQ_MASK, 0);
	wr(vd, VSOC_REG_CTRL, VSOC_CTRL_RUN | VSOC_CTRL_WDOG_EN |
			      (VSOC_WDOG_TIMEOUT << VSOC_CTRL_WDOG_SHIFT));
	return 0;
}

/* ------------------------------------------------------------------------ */
/* completion path                                                          */
/* ------------------------------------------------------------------------ */

/* Reclaim descriptors the device has handed back. Caller holds vd->lock. */
static unsigned int __vsoc_reclaim(struct vsoc_dev *vd)
{
	ktime_t now = ktime_get();
	ktime_t t_irq = vd->t_last_irq;
	unsigned int n = 0;

	while (vd->clean != vd->tail) {
		u32 slot = vd->clean;
		struct vsoc_desc *d = &vd->ring[slot];
		u32 flags = le32_to_cpu(READ_ONCE(d->flags));
		struct vsoc_req *rq;

		if (!(flags & VSOC_DFLAG_DONE))
			break;
		/* the device wrote crc before flags; do not read it before DONE */
		dma_rmb();
		rq = vd->slot_req[slot];
		vd->slot_req[slot] = NULL;
		if (rq) {
			ktime_t t_end = ktime_after(t_irq, rq->t_submit) ? t_irq : now;
			struct vsoc_event ev;

			rq->crc = le32_to_cpu(d->crc);
			rq->hw_err = VSOC_DFLAG_ERR(flags);
			rq->latency_ns = ktime_to_ns(ktime_sub(t_end, rq->t_submit));
			rq->completed = true;

			vd->st.transfers++;
			vd->st.bytes += rq->len;
			if (rq->hw_err)
				vd->st.errors++;
			if (!vd->st.lat_samples || rq->latency_ns < vd->st.lat_min_ns)
				vd->st.lat_min_ns = rq->latency_ns;
			if (rq->latency_ns > vd->st.lat_max_ns)
				vd->st.lat_max_ns = rq->latency_ns;
			vd->lat_sum += rq->latency_ns;
			vd->st.lat_samples++;

			ev = (struct vsoc_event){
				.seq = rq->seq, .len = rq->len, .crc = rq->crc,
				.hw_err = rq->hw_err, .latency_ns = rq->latency_ns,
				.timestamp_ns = ktime_to_ns(now),
			};
			kfifo_put(&vd->events, ev);     /* drops oldest-pending if full */
			trace_vsoc_complete(slot, rq->seq, rq->hw_err, rq->crc, rq->latency_ns);
			complete(&rq->done);
		}
		vd->clean = (slot + 1) & vd->mask;
		n++;
	}
	return n;
}

static unsigned int vsoc_reclaim(struct vsoc_dev *vd)
{
	unsigned long fl;
	unsigned int n;

	spin_lock_irqsave(&vd->lock, fl);
	n = __vsoc_reclaim(vd);
	spin_unlock_irqrestore(&vd->lock, fl);
	if (n) {
		wake_up_interruptible(&vd->space_wq);
		wake_up_interruptible(&vd->event_wq);
	}
	return n;
}

static irqreturn_t vsoc_hardirq(int irq, void *data)
{
	struct vsoc_dev *vd = data;
	/* IRQ_STATUS is in the always-on domain: readable even if the engine is gated */
	u32 st = rd(vd, VSOC_REG_IRQ_STATUS);
	bool ack = fault_lab != VSOC_FL_IRQ_ACK;

	if (!st || st == ~0u) {
		atomic64_inc(&vd->n_spurious);
		return IRQ_NONE;
	}
	vd->t_last_irq = ktime_get();
	atomic64_inc(&vd->n_irqs);
	/*
	 * Acknowledge exactly the bits we saw, before any processing. An event
	 * that arrives after this write sets its bit again and the device
	 * sends a new MSI; one that arrived before it is found by the drain
	 * loop in the thread, because the descriptor DONE write precedes the
	 * status update.
	 */
	if (ack)
		wr(vd, VSOC_REG_IRQ_STATUS, st);
	trace_vsoc_hardirq(st, ack);
	atomic_or(st, &vd->irq_bits);
	return IRQ_WAKE_THREAD;
}

static void vsoc_restart_after_error(struct vsoc_dev *vd, u32 bits)
{
	u32 st = rd(vd, VSOC_REG_STATUS);

	if (st != ~0u && (st & VSOC_STATUS_HALTED)) {
		dev_warn_ratelimited(vd->dev, "engine halted, error %u (irq 0x%x); restarting\n",
				     VSOC_STATUS_ERR(st), bits);
		wr(vd, VSOC_REG_CTRL, 0);       /* RUN=0 clears HALTED */
		wr(vd, VSOC_REG_CTRL, VSOC_CTRL_RUN | VSOC_CTRL_WDOG_EN |
				      (VSOC_WDOG_TIMEOUT << VSOC_CTRL_WDOG_SHIFT));
	}
}

static irqreturn_t vsoc_irq_thread(int irq, void *data)
{
	struct vsoc_dev *vd = data;
	u32 bits = atomic_xchg(&vd->irq_bits, 0);
	unsigned int total = 0, passes = 0, n;

	if (fault_lab == VSOC_FL_IRQ_ACK) {
		/*
		 * FAULT LAB 3 (wrong): process once, then acknowledge everything.
		 * A completion that lands between the reclaim and this write has
		 * its status bit cleared without ever being processed.
		 */
		total = vsoc_reclaim(vd);
		passes = 1;
		if (irq_thread_work_us)
			fsleep(irq_thread_work_us);
		wr(vd, VSOC_REG_IRQ_STATUS, ~0u);
	} else {
		do {
			n = vsoc_reclaim(vd);
			total += n;
			passes++;
		} while (n);
		/* same extra work; harmless because the ack happened in hardirq */
		if (irq_thread_work_us)
			fsleep(irq_thread_work_us);
	}
	trace_vsoc_thread_done(total, passes);

	if (bits & (VSOC_IRQ_ERR | VSOC_IRQ_WDOG))
		vsoc_restart_after_error(vd, bits);
	return IRQ_HANDLED;
}

/* ------------------------------------------------------------------------ */
/* submission                                                               */
/* ------------------------------------------------------------------------ */

static bool vsoc_has_space(struct vsoc_dev *vd)
{
	unsigned long fl;
	bool ok;

	spin_lock_irqsave(&vd->lock, fl);
	ok = !vd->recovering && ((vd->tail + 1) & vd->mask) != vd->clean;
	spin_unlock_irqrestore(&vd->lock, fl);
	return ok;
}

/*
 * Place one descriptor in the ring. If @doorbell, tell the device about
 * every descriptor queued so far.
 */
static int vsoc_submit(struct vsoc_dev *vd, struct vsoc_req *rq,
		       dma_addr_t src, dma_addr_t dst, u32 len, bool doorbell)
{
	unsigned long fl;
	struct vsoc_desc *d;
	u32 slot;
	long t;

	for (;;) {
		spin_lock_irqsave(&vd->lock, fl);
		if (vd->gone) {
			spin_unlock_irqrestore(&vd->lock, fl);
			return -ENODEV;
		}
		if (!vd->recovering && ((vd->tail + 1) & vd->mask) != vd->clean)
			break;
		spin_unlock_irqrestore(&vd->lock, fl);
		t = wait_event_interruptible_timeout(vd->space_wq, vsoc_has_space(vd),
						     msecs_to_jiffies(VSOC_XFER_TIMEOUT));
		if (t < 0)
			return t;
		if (t == 0)
			return -EBUSY;
	}

	slot = vd->tail;
	d = &vd->ring[slot];
	d->src = cpu_to_le64(src);
	d->dst = cpu_to_le64(dst);
	d->len = cpu_to_le32(len);
	d->crc = 0;
	d->rsvd = 0;
	/* descriptor body must be visible to the device before ownership */
	dma_wmb();
	WRITE_ONCE(d->flags, cpu_to_le32(VSOC_DFLAG_OWN | VSOC_DFLAG_IOC));

	rq->seq = ++vd->seq;
	rq->len = len;
	rq->completed = false;
	rq->aborted = false;
	vd->slot_req[slot] = rq;
	vd->tail = (slot + 1) & vd->mask;
	rq->t_submit = ktime_get();
	trace_vsoc_submit(slot, rq->seq, len, vd->tail);
	/*
	 * writel() on arm64 is a store-release style MMIO write preceded by a
	 * barrier that orders all earlier normal-memory writes, so the device
	 * cannot observe the new TAIL before the descriptor and its OWN bit.
	 */
	if (doorbell)
		wr(vd, VSOC_REG_TAIL_PTR, vd->tail);
	spin_unlock_irqrestore(&vd->lock, fl);
	return 0;
}

static void vsoc_doorbell(struct vsoc_dev *vd)
{
	unsigned long fl;

	spin_lock_irqsave(&vd->lock, fl);
	wr(vd, VSOC_REG_TAIL_PTR, vd->tail);
	spin_unlock_irqrestore(&vd->lock, fl);
}

/*
 * Recovery after a request timed out. The device may still own
 * descriptors, so buffers must not be unmapped before it is provably idle.
 */
static int vsoc_recover(struct vsoc_dev *vd, const char *why)
{
	unsigned long fl;
	u32 outstanding, v, slot;
	int ret;

	mutex_lock(&vd->recover_lock);
	spin_lock_irqsave(&vd->lock, fl);
	vd->recovering = true;
	/* completions whose interrupt was lost are still valid: take them */
	__vsoc_reclaim(vd);
	outstanding = (vd->tail - vd->clean) & vd->mask;
	spin_unlock_irqrestore(&vd->lock, fl);
	trace_vsoc_recover(why, outstanding);
	dev_warn(vd->dev, "recovery (%s): %u descriptor(s) outstanding, HEAD=%u STATUS=0x%08x IRQ_STATUS=0x%x\n",
		 why, outstanding, rd(vd, VSOC_REG_HEAD_PTR), rd(vd, VSOC_REG_STATUS),
		 rd(vd, VSOC_REG_IRQ_STATUS));

	/*
	 * Stop: the in-flight descriptor finishes or is aborted by the watchdog.
	 * A gated or vanished device reads all-ones, which has the IDLE bit
	 * set, so all-ones must not count as "idle".
	 */
	wr(vd, VSOC_REG_CTRL, 0);
	ret = readl_poll_timeout(vd->regs + VSOC_REG_STATUS, v,
				 v != ~0u && (v & VSOC_STATUS_IDLE), 100, 500000);
	if (ret) {
		/*
		 * The device cannot be proven idle, so it may still read or write
		 * the payload buffers. Wake every waiter with an error, but mark
		 * the requests so their buffers are leaked rather than freed:
		 * freed memory reused by the kernel could be corrupted by a late
		 * DMA write.
		 */
		dev_err(vd->dev, "engine not idle after stop (STATUS=0x%08x); device disabled\n", v);
		spin_lock_irqsave(&vd->lock, fl);
		for (slot = vd->clean; slot != vd->tail; slot = (slot + 1) & vd->mask) {
			struct vsoc_req *rq = vd->slot_req[slot];

			vd->slot_req[slot] = NULL;
			if (rq) {
				rq->aborted = true;
				rq->leak = true;
				rq->hw_err = 0xFF;
				complete(&rq->done);
			}
		}
		vd->st.timeouts += outstanding;
		WRITE_ONCE(vd->gone, true);
		spin_unlock_irqrestore(&vd->lock, fl);
		wake_up_interruptible(&vd->space_wq);
		wake_up_interruptible(&vd->event_wq);
		mutex_unlock(&vd->recover_lock);
		return -EIO;
	}

	spin_lock_irqsave(&vd->lock, fl);
	__vsoc_reclaim(vd);
	for (slot = vd->clean; slot != vd->tail; slot = (slot + 1) & vd->mask) {
		struct vsoc_req *rq = vd->slot_req[slot];

		vd->slot_req[slot] = NULL;
		if (rq) {
			rq->aborted = true;
			rq->hw_err = 0xFF;
			complete(&rq->done);
		}
	}
	vd->st.timeouts += outstanding;
	vd->st.recoveries++;
	vd->clean = vd->tail = 0;
	memset(vd->ring, 0, vd->ring_bytes);
	spin_unlock_irqrestore(&vd->lock, fl);

	ret = vsoc_hw_bringup(vd);
	if (!ret)
		ret = vsoc_hw_program_ring(vd);

	spin_lock_irqsave(&vd->lock, fl);
	vd->recovering = false;
	spin_unlock_irqrestore(&vd->lock, fl);
	wake_up_interruptible(&vd->space_wq);
	mutex_unlock(&vd->recover_lock);
	return ret;
}

/* Wait for a request; on timeout run recovery. Returns 0 if it completed. */
static int vsoc_wait(struct vsoc_dev *vd, struct vsoc_req *rq, unsigned int ms)
{
	unsigned long fl;
	bool done;

	if (wait_for_completion_timeout(&rq->done, msecs_to_jiffies(ms)))
		return rq->aborted ? -ETIMEDOUT : 0;

	vsoc_recover(vd, "request timeout");
	/* recovery (successful or not) completes every outstanding request */
	wait_for_completion(&rq->done);
	spin_lock_irqsave(&vd->lock, fl);
	done = rq->completed;
	spin_unlock_irqrestore(&vd->lock, fl);
	if (rq->leak)
		return -EIO;
	return done ? -ETIMEDOUT : -EIO;
}

/* ------------------------------------------------------------------------ */
/* payload buffers (streaming DMA)                                          */
/* ------------------------------------------------------------------------ */

static int vsoc_buf_map(struct vsoc_dev *vd, struct vsoc_buf *b)
{
	b->src_dma = dma_map_single(vd->dev, b->src, b->len, DMA_TO_DEVICE);
	if (dma_mapping_error(vd->dev, b->src_dma))
		return -ENOMEM;
	b->dst_dma = dma_map_single(vd->dev, b->dst, b->len, DMA_FROM_DEVICE);
	if (dma_mapping_error(vd->dev, b->dst_dma)) {
		dma_unmap_single(vd->dev, b->src_dma, b->len, DMA_TO_DEVICE);
		return -ENOMEM;
	}
	return 0;
}

/*
 * Give the buffers back to the CPU and return the CRC of what the CPU sees.
 * @out (optional) receives a copy of the destination as the CPU sees it.
 */
static u32 vsoc_buf_finish(struct vsoc_dev *vd, struct vsoc_buf *b, void *out)
{
	u32 sw_crc;

	if (fault_lab == VSOC_FL_DMA_SYNC) {
		/*
		 * FAULT LAB 2 (wrong): "sync for CPU" with the mapping's opposite
		 * direction, then read the buffer while it is still mapped. On a
		 * cache-coherent system without bounce buffers this happens to
		 * work; with swiotlb bouncing, no data is copied back and the CPU
		 * reads the stale original contents.
		 */
		dma_sync_single_for_cpu(vd->dev, b->dst_dma, b->len, DMA_TO_DEVICE);
		sw_crc = crc32_le(~0u, b->dst, b->len) ^ ~0u;
		if (out)
			memcpy(out, b->dst, b->len);
		dma_unmap_single(vd->dev, b->dst_dma, b->len, DMA_FROM_DEVICE);
	} else {
		/* unmapping a FROM_DEVICE buffer hands it to the CPU (and copies
		 * bounce buffers / invalidates caches as the platform requires) */
		dma_unmap_single(vd->dev, b->dst_dma, b->len, DMA_FROM_DEVICE);
		sw_crc = crc32_le(~0u, b->dst, b->len) ^ ~0u;
		if (out)
			memcpy(out, b->dst, b->len);
	}
	dma_unmap_single(vd->dev, b->src_dma, b->len, DMA_TO_DEVICE);
	return sw_crc;
}

static int vsoc_buf_alloc(struct vsoc_buf *b, u32 len)
{
	b->len = len;
	b->src = kmalloc(len, GFP_KERNEL);
	b->dst = kmalloc(len, GFP_KERNEL);
	if (!b->src || !b->dst) {
		kfree(b->src);
		kfree(b->dst);
		return -ENOMEM;
	}
	/* poison the destination: stale data is recognisable in a dump */
	memset(b->dst, 0xA5, len);
	init_completion(&b->rq.done);
	return 0;
}

static void vsoc_buf_free(struct vsoc_buf *b)
{
	kfree(b->src);
	kfree(b->dst);
}

/* ------------------------------------------------------------------------ */
/* ioctls                                                                   */
/* ------------------------------------------------------------------------ */

static void vsoc_snapshot_regs(struct vsoc_dev *vd, struct vsoc_regs *r)
{
	int i;

	/*
	 * CLK_RST is read last: its sticky GATED_ACCESS bit then tells whether
	 * any register in this snapshot was read while the engine was gated.
	 */
	for (i = 0; i < VSOC_NUM_REGS; i++)
		if (i * 4 != VSOC_REG_CLK_RST)
			r->r[i] = rd(vd, i * 4);
	r->r[VSOC_REG_CLK_RST / 4] = rd(vd, VSOC_REG_CLK_RST);
	if (r->r[VSOC_REG_CLK_RST / 4] & VSOC_CLKRST_GATED) {
		unsigned long fl;

		spin_lock_irqsave(&vd->lock, fl);
		vd->st.gated_accesses++;
		spin_unlock_irqrestore(&vd->lock, fl);
	}
}

/* register dump with the engine clock guaranteed on */
static int vsoc_read_regs(struct vsoc_dev *vd, struct vsoc_regs *r)
{
	int ret;

	if (fault_lab == VSOC_FL_RPM) {
		/* FAULT LAB 4 (wrong): no runtime-PM reference -> clock may be gated */
		vsoc_snapshot_regs(vd, r);
		return 0;
	}
	ret = pm_runtime_resume_and_get(vd->dev);
	if (ret)
		return ret;
	vsoc_snapshot_regs(vd, r);
	pm_runtime_put_autosuspend(vd->dev);
	return 0;
}

static long vsoc_ioc_xfer(struct vsoc_dev *vd, void __user *uarg)
{
	struct vsoc_xfer x;
	struct vsoc_buf b;
	void *out;
	int ret;

	if (copy_from_user(&x, uarg, sizeof(x)))
		return -EFAULT;
	if (x.flags || x.len < 4 || x.len > VSOC_MAX_XFER || (x.len & 3))
		return -EINVAL;
	ret = vsoc_buf_alloc(&b, x.len);
	if (ret)
		return ret;
	out = kmalloc(x.len, GFP_KERNEL);
	if (!out) {
		ret = -ENOMEM;
		goto free_buf;
	}
	if (copy_from_user(b.src, u64_to_user_ptr(x.src), x.len)) {
		ret = -EFAULT;
		goto free_out;
	}
	ret = pm_runtime_resume_and_get(vd->dev);
	if (ret)
		goto free_out;
	ret = vsoc_buf_map(vd, &b);
	if (ret)
		goto pm_put;
	ret = vsoc_submit(vd, &b.rq, b.src_dma, b.dst_dma, x.len, true);
	if (!ret)
		ret = vsoc_wait(vd, &b.rq, VSOC_XFER_TIMEOUT);
	if (b.rq.leak) {
		/* device may still own the buffers: leak them deliberately */
		dev_err_ratelimited(vd->dev, "leaking 2 x %u bytes of DMA buffers owned by an unresponsive device\n",
				    x.len);
		pm_runtime_put_autosuspend(vd->dev);
		kfree(out);
		return -EIO;
	}
	/* after completion or recovery the device no longer owns the buffers */
	x.sw_crc = vsoc_buf_finish(vd, &b, out);
	x.crc = b.rq.crc;
	x.hw_err = b.rq.hw_err;
	x.latency_ns = b.rq.latency_ns;
pm_put:
	pm_runtime_put_autosuspend(vd->dev);
	if (!ret) {
		if (copy_to_user(u64_to_user_ptr(x.dst), out, x.len) ||
		    copy_to_user(uarg, &x, sizeof(x)))
			ret = -EFAULT;
	}
free_out:
	kfree(out);
free_buf:
	vsoc_buf_free(&b);
	return ret;
}

static u32 lcg(u32 *s)
{
	*s = *s * 1664525u + 1013904223u;
	return *s;
}

static long vsoc_ioc_batch(struct vsoc_dev *vd, void __user *uarg)
{
	struct vsoc_batch bt;
	struct vsoc_buf *bufs;
	unsigned int i, j, submitted = 0;
	u32 seed, ms;
	ktime_t t0;
	int ret = 0;

	if (copy_from_user(&bt, uarg, sizeof(bt)))
		return -EFAULT;
	if (!bt.count || bt.count > vd->ring_len - 1 ||
	    bt.len < 4 || bt.len > VSOC_MAX_XFER || (bt.len & 3))
		return -EINVAL;
	ms = bt.timeout_ms ? min(bt.timeout_ms, 60000u) : VSOC_XFER_TIMEOUT;

	bufs = kcalloc(bt.count, sizeof(*bufs), GFP_KERNEL);
	if (!bufs)
		return -ENOMEM;
	seed = bt.seed;
	for (i = 0; i < bt.count; i++) {
		ret = vsoc_buf_alloc(&bufs[i], bt.len);
		if (ret)
			goto free;
		for (j = 0; j < bt.len / 4; j++)
			((u32 *)bufs[i].src)[j] = lcg(&seed);
	}
	ret = pm_runtime_resume_and_get(vd->dev);
	if (ret)
		goto free;
	for (i = 0; i < bt.count; i++) {
		ret = vsoc_buf_map(vd, &bufs[i]);
		if (ret)
			goto unmap;
	}
	t0 = ktime_get();
	/* queue everything, then one doorbell: completions arrive back to back */
	for (i = 0; i < bt.count; i++) {
		ret = vsoc_submit(vd, &bufs[i].rq, bufs[i].src_dma, bufs[i].dst_dma,
				  bt.len, false);
		if (ret)
			break;
		submitted++;
	}
	vsoc_doorbell(vd);

	bt.completed = bt.data_ok = bt.hw_errors = bt.timed_out = 0;
	for (i = 0; i < submitted; i++) {
		int w = vsoc_wait(vd, &bufs[i].rq, ms);

		if (w == 0) {
			bt.completed++;
			if (bufs[i].rq.hw_err)
				bt.hw_errors++;
		} else {
			bt.timed_out++;
		}
	}
	bt.elapsed_ns = ktime_to_ns(ktime_sub(ktime_get(), t0));
	ret = submitted == bt.count ? 0 : ret;
unmap:
	for (j = 0; j < i && j < bt.count; j++) {
		u32 sw;

		if (bufs[j].rq.leak) {
			/* device may still own them: never unmap or free */
			bufs[j].src = bufs[j].dst = NULL;
			ret = -EIO;
			continue;
		}
		sw = vsoc_buf_finish(vd, &bufs[j], NULL);

		if (j < submitted && bufs[j].rq.completed && !bufs[j].rq.hw_err &&
		    sw == bufs[j].rq.crc && !memcmp(bufs[j].src, bufs[j].dst, bt.len))
			bt.data_ok++;
	}
	pm_runtime_put_autosuspend(vd->dev);
	if (ret == -EIO)
		dev_err_ratelimited(vd->dev, "batch: leaking DMA buffers owned by an unresponsive device\n");
	if (!ret && copy_to_user(uarg, &bt, sizeof(bt)))
		ret = -EFAULT;
free:
	for (i = 0; i < bt.count; i++)
		vsoc_buf_free(&bufs[i]);
	kfree(bufs);
	return ret;
}

static void vsoc_fill_stats(struct vsoc_dev *vd, struct vsoc_stats *s)
{
	unsigned long fl;

	spin_lock_irqsave(&vd->lock, fl);
	*s = vd->st;
	s->lat_avg_ns = vd->st.lat_samples ? div64_u64(vd->lat_sum, vd->st.lat_samples) : 0;
	spin_unlock_irqrestore(&vd->lock, fl);
	s->irqs = atomic64_read(&vd->n_irqs);
	s->spurious_irqs = atomic64_read(&vd->n_spurious);
}

static long vsoc_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct vsoc_dev *vd = f->private_data;
	void __user *uarg = (void __user *)arg;
	unsigned long fl;

	if (READ_ONCE(vd->gone))
		return -ENODEV;

	switch (cmd) {
	case VSOC_IOC_INFO: {
		struct vsoc_info in = {
			.uapi_version = VSOC_UAPI_VERSION,
			.id_ver = rd(vd, VSOC_REG_ID_VER),      /* AON register */
			.ring_len = vd->ring_len,
			.irq_mode = vd->msi ? 1 : 2,
			.dma_mask_bits = dma_get_mask(vd->dev) == DMA_BIT_MASK(64) ? 64 : 32,
			.bar0_size = pci_resource_len(vd->pdev, 0),
			.fault_lab = fault_lab,
			.max_xfer = VSOC_MAX_XFER,
			.bar0_phys = pci_resource_start(vd->pdev, 0),
			.ring_dma = vd->ring_dma,
		};
		return copy_to_user(uarg, &in, sizeof(in)) ? -EFAULT : 0;
	}
	case VSOC_IOC_REGS: {
		struct vsoc_regs r;
		int ret = vsoc_read_regs(vd, &r);

		if (ret)
			return ret;
		return copy_to_user(uarg, &r, sizeof(r)) ? -EFAULT : 0;
	}
	case VSOC_IOC_XFER:
		return vsoc_ioc_xfer(vd, uarg);
	case VSOC_IOC_BATCH:
		return vsoc_ioc_batch(vd, uarg);
	case VSOC_IOC_STATS: {
		struct vsoc_stats s;

		vsoc_fill_stats(vd, &s);
		return copy_to_user(uarg, &s, sizeof(s)) ? -EFAULT : 0;
	}
	case VSOC_IOC_SET_FAULT: {
		u32 v;

		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (get_user(v, (u32 __user *)uarg))
			return -EFAULT;
		if (v & ~VSOC_FI_WRITABLE_MASK)
			return -EINVAL;
		wr(vd, VSOC_REG_FAULT_INJ, v);          /* AON register */
		return 0;
	}
	case VSOC_IOC_RESET_STATS:
		spin_lock_irqsave(&vd->lock, fl);
		memset(&vd->st, 0, sizeof(vd->st));
		vd->lat_sum = 0;
		spin_unlock_irqrestore(&vd->lock, fl);
		atomic64_set(&vd->n_irqs, 0);
		atomic64_set(&vd->n_spurious, 0);
		return 0;
	default:
		return -ENOTTY;
	}
}

/* ------------------------------------------------------------------------ */
/* file operations                                                          */
/* ------------------------------------------------------------------------ */

static int vsoc_open(struct inode *inode, struct file *f)
{
	struct vsoc_dev *vd = container_of(inode->i_cdev, struct vsoc_dev, cdev);

	if (READ_ONCE(vd->gone))
		return -ENODEV;
	kref_get(&vd->ref);
	f->private_data = vd;
	return nonseekable_open(inode, f);
}

static int vsoc_release(struct inode *inode, struct file *f)
{
	struct vsoc_dev *vd = f->private_data;

	kref_put(&vd->ref, vsoc_free);
	return 0;
}

static ssize_t vsoc_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	struct vsoc_dev *vd = f->private_data;
	struct vsoc_event ev[16];
	unsigned long fl;
	unsigned int n, max = min_t(size_t, count / sizeof(ev[0]), ARRAY_SIZE(ev));
	int ret;

	if (!max)
		return -EINVAL;
	for (;;) {
		if (READ_ONCE(vd->gone))
			return -ENODEV;
		spin_lock_irqsave(&vd->lock, fl);
		n = kfifo_out(&vd->events, ev, max);
		spin_unlock_irqrestore(&vd->lock, fl);
		if (n)
			break;
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(vd->event_wq,
					       !kfifo_is_empty(&vd->events) || READ_ONCE(vd->gone));
		if (ret)
			return ret;
	}
	if (copy_to_user(buf, ev, n * sizeof(ev[0])))
		return -EFAULT;
	return n * sizeof(ev[0]);
}

static __poll_t vsoc_poll(struct file *f, poll_table *wait)
{
	struct vsoc_dev *vd = f->private_data;

	poll_wait(f, &vd->event_wq, wait);
	if (READ_ONCE(vd->gone))
		return EPOLLERR | EPOLLHUP;
	return kfifo_is_empty(&vd->events) ? 0 : EPOLLIN | EPOLLRDNORM;
}

/* read-only view of the coherent descriptor ring */
static int vsoc_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct vsoc_dev *vd = f->private_data;
	unsigned long size = vma->vm_end - vma->vm_start;

	if (READ_ONCE(vd->gone))
		return -ENODEV;
	if (vma->vm_pgoff || size > PAGE_ALIGN(vd->ring_bytes))
		return -EINVAL;
	if (vma->vm_flags & VM_WRITE)
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE);
	/* only valid for memory obtained from dma_alloc_coherent() */
	return dma_mmap_coherent(vd->dev, vma, vd->ring, vd->ring_dma, vd->ring_bytes);
}

static const struct file_operations vsoc_fops = {
	.owner          = THIS_MODULE,
	.open           = vsoc_open,
	.release        = vsoc_release,
	.read           = vsoc_read,
	.poll           = vsoc_poll,
	.mmap           = vsoc_mmap,
	.unlocked_ioctl = vsoc_ioctl,
	.compat_ioctl   = compat_ptr_ioctl,
};

/* ------------------------------------------------------------------------ */
/* debugfs: /sys/kernel/debug/vsoc<N>/                                      */
/* ------------------------------------------------------------------------ */

static int vsoc_dbg_stats_show(struct seq_file *m, void *unused)
{
	struct vsoc_dev *vd = m->private;
	struct vsoc_stats s;

	vsoc_fill_stats(vd, &s);
	seq_printf(m, "transfers        %llu\n", s.transfers);
	seq_printf(m, "bytes            %llu\n", s.bytes);
	seq_printf(m, "irqs             %llu\n", s.irqs);
	seq_printf(m, "spurious_irqs    %llu\n", s.spurious_irqs);
	seq_printf(m, "errors           %llu\n", s.errors);
	seq_printf(m, "timeouts         %llu\n", s.timeouts);
	seq_printf(m, "recoveries       %llu\n", s.recoveries);
	seq_printf(m, "runtime_suspends %llu\n", s.runtime_suspends);
	seq_printf(m, "runtime_resumes  %llu\n", s.runtime_resumes);
	seq_printf(m, "gated_accesses   %llu\n", s.gated_accesses);
	seq_printf(m, "irq_mode         %s\n", vd->msi ? "msi" : "intx");
	seq_printf(m, "ring             len=%u tail=%u clean=%u\n", vd->ring_len, vd->tail, vd->clean);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(vsoc_dbg_stats);

static int vsoc_dbg_latency_show(struct seq_file *m, void *unused)
{
	struct vsoc_dev *vd = m->private;
	struct vsoc_stats s;

	vsoc_fill_stats(vd, &s);
	seq_puts(m, "# doorbell -> interrupt, emulated system (QEMU + RTL co-simulation)\n");
	seq_printf(m, "samples %llu\nmin_ns  %llu\navg_ns  %llu\nmax_ns  %llu\n",
		   s.lat_samples, s.lat_min_ns, s.lat_avg_ns, s.lat_max_ns);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(vsoc_dbg_latency);

static const char *const vsoc_reg_names[VSOC_NUM_REGS] = {
	"ID_VER", "CLK_RST", "CTRL", "STATUS", "IRQ_STATUS", "IRQ_MASK",
	"RING_BASE_LO", "RING_BASE_HI", "RING_LEN", "TAIL_PTR", "HEAD_PTR",
	"CRC_RESULT", "FAULT_INJ", "SCRATCH", "DONE_COUNT", "(0x3C)",
};

static int vsoc_dbg_regs_show(struct seq_file *m, void *unused)
{
	struct vsoc_dev *vd = m->private;
	struct vsoc_regs r;
	int i, ret;

	ret = vsoc_read_regs(vd, &r);
	if (ret)
		return ret;
	for (i = 0; i < VSOC_NUM_REGS - 1; i++)
		seq_printf(m, "0x%02x %-13s 0x%08x\n", i * 4, vsoc_reg_names[i], r.r[i]);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(vsoc_dbg_regs);

static int vsoc_dbg_ring_show(struct seq_file *m, void *unused)
{
	struct vsoc_dev *vd = m->private;
	u32 i;

	seq_printf(m, "# ring_dma=%pad len=%u tail=%u clean=%u\n", &vd->ring_dma,
		   vd->ring_len, vd->tail, vd->clean);
	seq_puts(m, "# slot src                dst                len    flags      crc\n");
	for (i = 0; i < vd->ring_len; i++) {
		struct vsoc_desc *d = &vd->ring[i];

		if (!d->len && !d->flags)
			continue;
		seq_printf(m, "%5u  0x%016llx 0x%016llx %6u 0x%08x 0x%08x\n", i,
			   le64_to_cpu(d->src), le64_to_cpu(d->dst), le32_to_cpu(d->len),
			   le32_to_cpu(d->flags), le32_to_cpu(d->crc));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(vsoc_dbg_ring);

/* ------------------------------------------------------------------------ */
/* runtime PM: gate the engine clock while no descriptor is outstanding     */
/* ------------------------------------------------------------------------ */

static int vsoc_runtime_suspend(struct device *dev)
{
	struct vsoc_dev *vd = pci_get_drvdata(to_pci_dev(dev));
	unsigned long fl;
	bool busy;

	spin_lock_irqsave(&vd->lock, fl);
	busy = vd->clean != vd->tail || vd->recovering;
	if (!busy)
		vd->st.runtime_suspends++;
	spin_unlock_irqrestore(&vd->lock, fl);
	if (busy)
		return -EBUSY;
	wr(vd, VSOC_REG_CLK_RST, 0);            /* engine state is retained while gated */
	trace_vsoc_rpm(false, rd(vd, VSOC_REG_CLK_RST));
	return 0;
}

static int vsoc_runtime_resume(struct device *dev)
{
	struct vsoc_dev *vd = pci_get_drvdata(to_pci_dev(dev));
	unsigned long fl;
	u32 v;
	int ret;

	wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN);
	if (fault_lab == VSOC_FL_CLK_SEQ) {
		/* FAULT LAB 1 (wrong): use the engine as soon as the clock is requested */
		v = rd(vd, VSOC_REG_CLK_RST);
	} else {
		ret = readl_poll_timeout(vd->regs + VSOC_REG_CLK_RST, v,
					 v & VSOC_CLKRST_PLL_LOCK, 10, 100000);
		if (ret) {
			dev_err(dev, "runtime resume: clock did not lock (CLK_RST=0x%08x)\n", v);
			return ret;
		}
	}
	if (!(v & VSOC_CLKRST_RST_DONE)) {
		/* engine lost its state (should not happen with clock gating) */
		ret = vsoc_hw_bringup(vd);
		if (!ret)
			ret = vsoc_hw_program_ring(vd);
		if (ret)
			return ret;
	}
	spin_lock_irqsave(&vd->lock, fl);
	vd->st.runtime_resumes++;
	spin_unlock_irqrestore(&vd->lock, fl);
	trace_vsoc_rpm(true, v);
	return 0;
}

static const struct dev_pm_ops vsoc_pm_ops = {
	RUNTIME_PM_OPS(vsoc_runtime_suspend, vsoc_runtime_resume, NULL)
};

/* ------------------------------------------------------------------------ */
/* probe / remove                                                           */
/* ------------------------------------------------------------------------ */

static void vsoc_report_el(struct vsoc_dev *vd)
{
#ifdef CONFIG_ARM64
	/*
	 * Proof of the exception level the kernel executes at
	 * (docs/BOOT_FLOW.md). The entry level is in the boot log ("CPU: All
	 * CPU(s) started at ELx"); is_hyp_mode_available() would tell us too,
	 * but its __boot_cpu_mode symbol is not exported to modules.
	 */
	dev_info(vd->dev, "kernel executing at EL%llu (CurrentEL)\n",
		 (read_sysreg(CurrentEL) >> 2) & 3);
#endif
}

static int vsoc_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct vsoc_dev *vd;
	u32 idv;
	int ret, nvec;

	if (ring_len < VSOC_RING_MIN || ring_len > VSOC_RING_MAX || !is_power_of_2(ring_len)) {
		dev_err(dev, "ring_len=%u invalid (power of two, %d..%d)\n",
			ring_len, VSOC_RING_MIN, VSOC_RING_MAX);
		return -EINVAL;
	}

	vd = kzalloc(sizeof(*vd), GFP_KERNEL);
	if (!vd)
		return -ENOMEM;
	kref_init(&vd->ref);
	vd->pdev = pdev;
	vd->dev = dev;
	vd->ring_len = ring_len;
	vd->mask = ring_len - 1;
	vd->ring_bytes = ring_len * sizeof(struct vsoc_desc);
	spin_lock_init(&vd->lock);
	mutex_init(&vd->recover_lock);
	init_waitqueue_head(&vd->space_wq);
	init_waitqueue_head(&vd->event_wq);
	INIT_KFIFO(vd->events);
	vd->slot_req = kcalloc(ring_len, sizeof(*vd->slot_req), GFP_KERNEL);
	if (!vd->slot_req) {
		ret = -ENOMEM;
		goto err_free;
	}

	ret = pcim_enable_device(pdev);
	if (ret)
		goto err_free;
	vd->regs = pcim_iomap_region(pdev, 0, DRV_NAME);
	if (IS_ERR(vd->regs)) {
		ret = PTR_ERR(vd->regs);
		goto err_free;
	}
	if (pci_resource_len(pdev, 0) < VSOC_BAR0_SIZE) {
		dev_err(dev, "BAR0 too small (%pa)\n", &pdev->resource[0].end);
		ret = -ENODEV;
		goto err_free;
	}
	idv = rd(vd, VSOC_REG_ID_VER);
	if (idv != VSOC_ID_VER_VALUE) {
		dev_err(dev, "unexpected ID_VER 0x%08x (expected 0x%08x)\n", idv, VSOC_ID_VER_VALUE);
		ret = -ENODEV;
		goto err_free;
	}

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
		if (ret) {
			dev_err(dev, "no usable DMA mask\n");
			goto err_free;
		}
	}
	pci_set_master(pdev);

	ret = vsoc_hw_bringup(vd);
	if (ret)
		goto err_free;

	vd->ring = dmam_alloc_coherent(dev, vd->ring_bytes, &vd->ring_dma, GFP_KERNEL);
	if (!vd->ring) {
		ret = -ENOMEM;
		goto err_free;
	}

	nvec = pci_alloc_irq_vectors(pdev, 1, 1,
				     force_intx ? PCI_IRQ_INTX : PCI_IRQ_MSI | PCI_IRQ_INTX);
	if (nvec < 0) {
		ret = nvec;
		goto err_free;
	}
	vd->msi = pdev->msi_enabled;
	ret = devm_request_threaded_irq(dev, pci_irq_vector(pdev, 0), vsoc_hardirq,
					vsoc_irq_thread,
					IRQF_ONESHOT | (vd->msi ? 0 : IRQF_SHARED),
					DRV_NAME, vd);
	if (ret)
		goto err_free;

	ret = vsoc_hw_program_ring(vd);
	if (ret)
		goto err_free;

	/* char device /dev/vsoc<N> */
	vd->minor = ida_alloc_max(&vsoc_ida, VSOC_MAX_DEVS - 1, GFP_KERNEL);
	if (vd->minor < 0) {
		ret = vd->minor;
		goto err_free;
	}
	vd->devt = MKDEV(MAJOR(vsoc_devt_base), vd->minor);
	cdev_init(&vd->cdev, &vsoc_fops);
	vd->cdev.owner = THIS_MODULE;
	ret = cdev_add(&vd->cdev, vd->devt, 1);
	if (ret)
		goto err_ida;
	vd->chrdev = device_create(vsoc_class, dev, vd->devt, vd, "vsoc%d", vd->minor);
	if (IS_ERR(vd->chrdev)) {
		ret = PTR_ERR(vd->chrdev);
		goto err_cdev;
	}

	vd->dbg = debugfs_create_dir(dev_name(vd->chrdev), NULL);
	debugfs_create_file("stats", 0444, vd->dbg, vd, &vsoc_dbg_stats_fops);
	debugfs_create_file("irq_latency", 0444, vd->dbg, vd, &vsoc_dbg_latency_fops);
	debugfs_create_file("regs", 0444, vd->dbg, vd, &vsoc_dbg_regs_fops);
	debugfs_create_file("ring", 0444, vd->dbg, vd, &vsoc_dbg_ring_fops);

	pci_set_drvdata(pdev, vd);

	/* runtime PM: allow (PCI core forbids by default) and drop probe's reference */
	pm_runtime_set_autosuspend_delay(dev, VSOC_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_allow(dev);
	pm_runtime_put_autosuspend(dev);

	dev_info(dev, "vSoC accelerator v%u.%u: BAR0 %pR, %s, DMA mask %d-bit, ring %u x %zu B @ %pad -> /dev/%s%s\n",
		 (idv >> 8) & 0xFF, idv & 0xFF, &pdev->resource[0],
		 vd->msi ? "MSI" : "INTx", dma_get_mask(dev) == DMA_BIT_MASK(64) ? 64 : 32,
		 vd->ring_len, sizeof(struct vsoc_desc), &vd->ring_dma, dev_name(vd->chrdev),
		 fault_lab ? " [FAULT LAB ACTIVE]" : "");
	if (fault_lab)
		dev_warn(dev, "fault_lab=%u: a deliberately wrong code path is enabled\n", fault_lab);
	vsoc_report_el(vd);
	return 0;

err_cdev:
	cdev_del(&vd->cdev);
err_ida:
	ida_free(&vsoc_ida, vd->minor);
err_free:
	kref_put(&vd->ref, vsoc_free);
	return ret;
}

static void vsoc_remove(struct pci_dev *pdev)
{
	struct vsoc_dev *vd = pci_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	u32 v;

	/* balance probe: the PCI core resumed the device before calling us */
	pm_runtime_get_noresume(dev);
	pm_runtime_forbid(dev);
	pm_runtime_dont_use_autosuspend(dev);

	WRITE_ONCE(vd->gone, true);
	wake_up_interruptible(&vd->event_wq);
	wake_up_interruptible(&vd->space_wq);
	debugfs_remove_recursive(vd->dbg);
	device_destroy(vsoc_class, vd->devt);
	cdev_del(&vd->cdev);
	ida_free(&vsoc_ida, vd->minor);

	/* quiesce before the managed ring and IRQ are released */
	wr(vd, VSOC_REG_CTRL, 0);
	if (readl_poll_timeout(vd->regs + VSOC_REG_STATUS, v,
			       v != ~0u && (v & VSOC_STATUS_IDLE), 100, 500000))
		dev_err(dev, "engine not idle at remove (STATUS=0x%08x)\n", v);
	wr(vd, VSOC_REG_IRQ_MASK, VSOC_IRQ_ALL);
	wr(vd, VSOC_REG_CLK_RST, 0);
	kref_put(&vd->ref, vsoc_free);
}

static const struct pci_device_id vsoc_ids[] = {
	{ PCI_DEVICE(VSOC_PCI_VENDOR_ID, VSOC_PCI_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, vsoc_ids);

static struct pci_driver vsoc_driver = {
	.name     = DRV_NAME,
	.id_table = vsoc_ids,
	.probe    = vsoc_probe,
	.remove   = vsoc_remove,
	.driver.pm = pm_ptr(&vsoc_pm_ops),
};

static int __init vsoc_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&vsoc_devt_base, 0, VSOC_MAX_DEVS, DRV_NAME);
	if (ret)
		return ret;
	vsoc_class = class_create("vsoc");          /* single-argument form since 6.4 */
	if (IS_ERR(vsoc_class)) {
		ret = PTR_ERR(vsoc_class);
		goto err_region;
	}
	ret = pci_register_driver(&vsoc_driver);
	if (ret)
		goto err_class;
	return 0;

err_class:
	class_destroy(vsoc_class);
err_region:
	unregister_chrdev_region(vsoc_devt_base, VSOC_MAX_DEVS);
	return ret;
}

static void __exit vsoc_exit(void)
{
	pci_unregister_driver(&vsoc_driver);
	class_destroy(vsoc_class);
	unregister_chrdev_region(vsoc_devt_base, VSOC_MAX_DEVS);
}

module_init(vsoc_init);
module_exit(vsoc_exit);

MODULE_DESCRIPTION("vSoC-Bringup DMA/CRC accelerator (pre-silicon co-simulation)");
MODULE_AUTHOR("Vidhyashree K Shetty");
MODULE_LICENSE("GPL");
