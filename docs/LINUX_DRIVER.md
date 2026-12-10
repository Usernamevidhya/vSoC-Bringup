# Linux Driver — `vsoc_pcie.ko`

Out-of-tree PCI driver for Linux 6.18 (`driver/vsoc_pcie.c`, ~1400 lines),
built with `W=1` and no warnings by `scripts/build_driver.sh`.
User/kernel ABI: `include/vsoc_uapi.h`. Register map: `include/vsoc_regs.h`
(kept identical to the RTL header by `tests/rtl/test_header_sync.py`).

```
insmod vsoc_pcie.ko [ring_len=64] [force_intx=1] [fault_lab=N] [irq_thread_work_us=N]
```

## 1. Probe sequence

```mermaid
flowchart TD
    A[pcim_enable_device] --> B["pcim_iomap_region(BAR0)"]
    B --> C{"ID_VER == 0x56430100?"}
    C -- no --> X[-ENODEV]
    C -- yes --> D["dma_set_mask_and_coherent(64)<br/>fallback 32"]
    D --> E[pci_set_master]
    E --> F["clock + reset bring-up<br/>CLK_EN → poll PLL_LOCK → SOFT_RST → poll RST_DONE"]
    F --> G["dmam_alloc_coherent(ring)"]
    G --> H["pci_alloc_irq_vectors(MSI | INTx)<br/>devm_request_threaded_irq"]
    H --> I["program ring, read back RING_LEN,<br/>unmask, RUN | WDOG_EN"]
    I --> J["cdev /dev/vsocN, debugfs"]
    J --> K["runtime PM: allow, autosuspend 50 ms"]
```

Everything allocated in probe is device-managed (`pcim_`, `dmam_`, `devm_`)
except the per-device structure, which is reference-counted. An open file
can outlive `remove()`, so the structure is freed on the last `close()`,
and every file operation checks a `gone` flag.

## 2. DMA: coherent vs. streaming

| | Descriptor ring | Payload buffers |
|---|---|---|
| Shared how | continuously, CPU and device both read and write it | one side at a time |
| API | `dmam_alloc_coherent()` | `dma_map_single()` / `dma_unmap_single()` |
| Direction | n/a | `DMA_TO_DEVICE` (source), `DMA_FROM_DEVICE` (destination) |
| Ownership hand-off | ordering barriers (`dma_wmb`, `dma_rmb`) | map = device owns, unmap = CPU owns |

**Coherent does not mean uncached.** It means CPU and device see each
other's writes without explicit maintenance. On a cache-coherent
interconnect that memory is normally *cached*; on a non-coherent one the
DMA layer makes it uncached or write-combined. The driver must not assume
either; it only relies on the guarantee, plus barriers for ordering.

**Streaming** mappings may involve cache maintenance or bounce buffers
(swiotlb). That work happens at map, unmap and sync time and depends on the
direction, so the CPU must not touch the buffer while the device owns it.
Fault-lab scenario 2 shows what happens otherwise.

DMA addresses (`dma_addr_t`) are bus addresses from the DMA API. They are
never computed from virtual or physical addresses. With `swiotlb=force`
they point into the bounce pool (`0x7eb0xxxx`) rather than at the buffer:
proof that the driver never assumed they were the same.

## 3. Submission and ordering

```c
d->src = cpu_to_le64(src); d->dst = ...; d->len = ...; d->crc = 0;
dma_wmb();                                             /* body before ownership */
WRITE_ONCE(d->flags, cpu_to_le32(VSOC_DFLAG_OWN | VSOC_DFLAG_IOC));
vd->tail = (slot + 1) & vd->mask;
writel(vd->tail, regs + VSOC_REG_TAIL_PTR);            /* doorbell */
```

* `dma_wmb()` orders the descriptor body before the OWN bit, as seen by
  the device. It is the lighter barrier meant for coherent DMA memory.
* No separate `wmb()` before the doorbell: on arm64, `writel()` contains a
  barrier ordering all prior normal-memory writes before the MMIO write.
* Completion: when `DONE` is seen, `dma_rmb()` comes before reading `crc`,
  matching the hardware's write order (CRC first, flags last).
* Little-endian descriptor fields (`__le32/__le64`) make the layout
  correct on any CPU endianness.

## 4. Interrupts

```c
/* hardirq: AON register, valid even if the engine clock is gated */
st = readl(IRQ_STATUS);
if (!st || st == ~0u) return IRQ_NONE;   /* spurious, or device gone */
writel(st, IRQ_STATUS);                  /* ack exactly what was seen, first */
return IRQ_WAKE_THREAD;
/* thread */
do { n = vsoc_reclaim(vd); } while (n);  /* drain until nothing is DONE */
```

* `pci_alloc_irq_vectors(1, 1, PCI_IRQ_MSI | PCI_IRQ_INTX)`: MSI
  preferred, INTx fallback (`force_intx=1`; verified: GICv3 level IRQ 36,
  51 interrupts in `driver_intx.sh`).
* `IRQF_ONESHOT` keeps the line masked until the thread finishes;
  `IRQF_SHARED` only for INTx.
* Why this ordering is race-free, and what happens without it, is
  fault-lab scenario 3.
* After an `ERR`/`WDOG` interrupt the thread restarts a halted engine
  (`RUN=0` clears HALTED, then `RUN=1`).

## 5. Timeouts and recovery

A request that does not complete in 2 s triggers `vsoc_recover()`:

1. Mark the ring "recovering" (submitters wait), take completions whose
   interrupt was lost (they are valid).
2. `RUN=0`, then poll `STATUS.IDLE` (up to 500 ms). All-ones is *not*
   idle: a gated or vanished device reads `0xFFFFFFFF`, which has the IDLE
   bit set.
3. Idle: abort the remaining descriptors, soft reset, reprogram, resume.
4. Not idle: the device may still access the payload buffers. Every
   waiter gets `-EIO`, and those buffers are **deliberately leaked**,
   never unmapped or freed. Freed memory that a DMA engine later writes
   corrupts unrelated kernel data, which is far worse than a leak.

Step 4 fixed a real bug found in the fault lab: the waiting process used
to hang forever in `wait_for_completion()`.

## 6. Runtime power management

The engine clock is gated whenever nothing is outstanding:
`runtime_suspend` writes `CLK_EN=0` (engine state is retained);
`runtime_resume` writes `CLK_EN=1` and polls `PLL_LOCK`. Every engine
access holds a reference (`pm_runtime_resume_and_get` …
`pm_runtime_put_autosuspend`); submission holds one until completion.
Interrupt handling needs none, because `IRQ_STATUS` is always-on.
PCI devices start with runtime PM *forbidden*, so probe calls
`pm_runtime_allow()` and remove balances it with `pm_runtime_forbid()`.

## 7. Character device `/dev/vsoc0`

| Operation | Purpose |
|---|---|
| `ioctl VSOC_IOC_INFO` | ID, ring, IRQ mode, DMA mask, BAR, fault-lab mode |
| `ioctl VSOC_IOC_REGS` | register snapshot with the clock held on (CLK_RST read last so `GATED_ACCESS` covers the snapshot) |
| `ioctl VSOC_IOC_XFER` | copy a user buffer through the engine; returns hardware CRC, CRC of what the CPU received, error code, latency |
| `ioctl VSOC_IOC_BATCH` | up to `ring_len-1` descriptors with one doorbell (back-to-back completions) |
| `ioctl VSOC_IOC_STATS` / `RESET_STATS` | counters |
| `ioctl VSOC_IOC_SET_FAULT` | write `FAULT_INJ` (needs `CAP_SYS_ADMIN`) |
| `read()` | completion events (`struct vsoc_event`), blocking or `O_NONBLOCK` |
| `poll()` | `EPOLLIN` when events are queued |
| `mmap()` | **read-only** view of the descriptor ring via `dma_mmap_coherent()`; writable mappings are refused |

Input validation: lengths 4..65536 and multiples of 4, `flags` must be 0,
batch count within the ring, fault bits within the writable mask, user
pointers only through `copy_from_user`/`copy_to_user`. `vsoc_test`
checks that a 6-byte transfer is rejected.

`dma_mmap_coherent()` is used only on the coherent ring, never on
streaming buffers, as the API requires.

## 8. Debugging interfaces

| Interface | Content |
|---|---|
| `/sys/kernel/debug/vsoc0/stats` | transfers, bytes, irqs, spurious, errors, timeouts, recoveries, runtime PM counts, gated accesses |
| `/sys/kernel/debug/vsoc0/irq_latency` | doorbell → interrupt min/avg/max |
| `/sys/kernel/debug/vsoc0/regs` | named register dump (with PM reference) |
| `/sys/kernel/debug/vsoc0/ring` | descriptor ring |
| `/sys/kernel/tracing/events/vsoc/` | `vsoc_submit`, `vsoc_hardirq`, `vsoc_complete`, `vsoc_thread_done`, `vsoc_recover`, `vsoc_rpm` |
| `/sys/kernel/debug/dma-api/error_count` | kernel DMA-API checker (`CONFIG_DMA_API_DEBUG`) |

Latency numbers describe the **emulated** system (QEMU + RTL over
sockets) and include queueing behind earlier descriptors. From
`logs/boot_tfa_driver.log`: 86 samples, min 0.40 ms, max 0.94 s. They say
nothing about silicon performance.

## 9. Kernel API notes for 6.18

| API | Note |
|---|---|
| `class_create(name)` | single argument since 6.4 |
| `pcim_iomap_region()` | preferred over the older `pcim_iomap_regions()` |
| `PCI_IRQ_INTX` | replaced `PCI_IRQ_LEGACY` |
| `__assign_str(field)` | one argument since 6.10 (trace events) |
| `pm_runtime_put_autosuspend()` | marks the device last-busy itself since 6.17 |
| `vm_flags_clear()` | required instead of writing `vma->vm_flags` (6.3+) |
| `is_hyp_mode_available()` | uses `__boot_cpu_mode`, which is **not exported** to modules; the driver reads `CurrentEL` instead |

## 10. Tests

`tests/linux/test_driver.py` boots TF-A → U-Boot → Linux and runs
`boot/initramfs/tests/driver.sh` (28 checks), `driver_intx.sh` (6) and
`trace.sh`. Checks cover load, enumeration and MSI, every ioctl,
read/poll, mmap (including write refusal), DMA at 4 B / random / 64 KiB,
32-descriptor batches, five injected hardware faults with recovery,
runtime suspend and resume, invalid input, DMA-API error count = 0,
unload and reload. The suite also asserts that the kernel log contains no
`WARNING`, `BUG` or `Oops`.
