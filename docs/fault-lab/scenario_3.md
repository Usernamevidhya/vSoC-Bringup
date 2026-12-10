# Fault Lab — Scenario 3: Interrupt race condition

**Bug:** the interrupt handler processes completed descriptors first and
acknowledges *all* status bits afterwards (`writel(~0, IRQ_STATUS)`),
without re-checking the ring (`fault_lab=3`).

Reproduce:

```bash
scripts/run_qemu.sh --mode tfa --run faultlab \
    --append "vsoc.case=3 vsoc.fl=3 vsoc.work=300 vsoc.runs=20" \
    --bridge-log logs/faultlab/s3_bug_bridge.log --vcd waveforms/curated/s3_bug.vcd.gz
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=3 vsoc.fl=0 vsoc.work=300 vsoc.runs=20"
python3 -m pytest tests/faultlab -k s3
```

> **Simulated vs. real.** The race is real software behaviour; the
> completion timing comes from the emulated system. Because the race
> window is narrow, the reproduction uses a documented amplifier,
> `irq_thread_work_us`. It is extra work in the IRQ thread after draining
> the ring, standing in for buffer refill or accounting, and it is
> **applied identically to the faulty and the correct driver**. The only
> difference between the two runs is the acknowledgement order.

### 1. Initial system state
Driver loaded, MSI enabled, ring of 64 descriptors. Each burst submits
63 four-byte descriptors with a single doorbell, so completions arrive
back to back (about 0.5 ms apart in the emulated system).

### 2. Fault injection method
Faulty path in `vsoc_hardirq()` / `vsoc_irq_thread()`:

```c
/* hardirq: no acknowledgement */
/* thread: */
total = vsoc_reclaim(vd);              /* one pass over the ring */
fsleep(irq_thread_work_us);            /* other work (also in the correct driver) */
wr(vd, VSOC_REG_IRQ_STATUS, ~0u);      /* acknowledge everything */
```

### 3. Expected behaviour
All 63 descriptors of every burst complete and wake their waiters
promptly; no timeouts, no recoveries.

### 4. Actual observed behaviour

| Driver | Amplifier | Bursts with a lost completion | Recoveries | Evidence (`logs/faultlab/evidence/`) |
|---|---|---|---|---|
| faulty | 0 µs | 0 / 20 | 0 | `s3_bug_work0.log` |
| correct | 0 µs | 0 / 20 | 0 | `s3_fix_work0.log` |
| faulty | 300 µs | **21 / 32** (6/12, 15/20) | 21 | `s3_bug_work300_run{1,2}.log` |
| correct | 300 µs | **0 / 32** (0/12, 0/20) | 0 | `s3_fix_work300_run{1,2}.log` |

The first two rows are the honest baseline: without amplification the
window is a few microseconds and did not trigger in 20 bursts. That is
exactly how such bugs escape testing. A lost burst looks like:

```
BATCH count=63 len=4 completed=62 data_ok=63 hw_errors=0 timed_out=1 elapsed=2041965us
```

The data is correct (`data_ok=63`); the driver simply never *noticed*
the last completion until the 2 s timeout and recovery found it.
The faulty driver also takes noticeably fewer interrupts for the same work
(`FL irqs=` in the logs), because events coalesce while a status bit
stays unacknowledged.

### 5. Relevant logs
Kernel trace (`evidence/s3_bug_work300_run2.log`):
```
<idle>-0   0.837905: vsoc_hardirq: irq_status=0x1 acked_in_hardirq=0
irq/16     0.837978: vsoc_complete: slot=61 seq=62 hw_err=0 crc=0x1733c1b3
irq/16     0.838482: vsoc_thread_done: reclaimed=3 passes=1
vsoc_test  2.854320: vsoc_complete: slot=62 seq=63 hw_err=0 crc=0xa1f7c56b   <- 2 s later, by the waiter
vsoc_test  2.854538: vsoc_recover: reason=request timeout outstanding=0
```

RTL-side log (`evidence/s3_bug_work300_run1_bridge.log`, the run the
waveform below comes from), same failure seen from the device:
```
[     14139] DMA  W 0x000000004192e754 <- 0x00000006      descriptor N: flags DONE|IOC
[     14141] MSI    vector 0
[     14146] MMIO R IRQ_STATUS   (0x010) -> 0x00000001    hardirq reads, does not ack
[     14143..14161]                                       descriptor N+1 fetched, copied, CRC 0xa1f7c56b
[     14163] DMA  W 0x000000004192e774 <- 0x00000006      descriptor N+1: DONE (status already 1: no MSI)
[     14165] MMIO W IRQ_STATUS   (0x010) <- 0xffffffff    thread acks everything -> N+1's event erased
[     14166] INTx   level 0
           ... nothing until recovery:
[     14169] MMIO W CTRL         (0x008) <- 0x00000000
```
Both runs lose the same descriptor (slot 62, CRC `0xa1f7c56b`): every
burst uses the same pattern seed, and the last descriptor of a burst is
the only one no later interrupt can rescue.

### 6. Waveform observations
![faulty](../img/s3_bug.png)

`irq_status` becomes 1 with descriptor N's MSI and **stays 1** while
descriptor N+1 runs (`state` 1→7, `head` 03b→03c). That is correct
hardware behaviour: an MSI is an edge, and a bit that is already pending
does not produce a second message. The CSR write to `0x010` (the
ack-all) then clears it: `irq_level` drops with no `msi_req` pulse for
N+1 anywhere.

![fixed](../img/s3_fix.png)

Correct driver: the hardirq acknowledges exactly the bit it read
(`0x1`, cycle 8269). `irq_status` returns to 0, so the next completion
(8274) makes it go 0→1 again and the device sends a new MSI (8276).

### 7. Root-cause analysis
Two facts combine:

1. **MSI is edge-like.** The device signals *transitions* of the
   pending state, not the state itself. While a status bit stays set,
   further events of the same kind are coalesced.
2. **Acknowledge-after-process leaves a window.** Any completion between
   the driver's last look at the ring and its acknowledgement is
   recorded only in a status bit that the acknowledgement then erases.
   No new edge ever occurs for it. It is processed only if a *later*
   interrupt happens to drain the ring, so it is permanently lost only
   when it is the last event of a burst, which is why the bug shows up
   as an occasional timeout rather than a steady failure.

Writing `0xFFFFFFFF` makes it worse by also clearing bits for event types
the handler never looked at.

### 8. Software correction
```c
/* hardirq */
st = readl(regs + IRQ_STATUS);
writel(st, regs + IRQ_STATUS);        /* 1. ack exactly what was seen, first */
/* thread */
do {                                  /* 2. then drain until nothing is left */
        n = vsoc_reclaim(vd);
} while (n);
```
After step 1, any new event sets its bit again, causing a new edge and
a new MSI. Any event that happened before step 1 is found by step 2,
because the hardware writes the descriptor's DONE flag *before* raising
the status bit (see [ARCHITECTURE.md](../ARCHITECTURE.md) §4.2).
The driver uses the descriptor DONE bit, not the interrupt count, as the
source of truth.

### 9. Hardware correction
The RTL already contains the hardware half of the fix. Its MSI "re-arm"
rule sends a new message whenever software writes `IRQ_STATUS` or unmasks
while a bit is still pending, and a same-cycle event beats a W1C clear
(verified by `irq_set_wins` and by mutation testing). These rules make
the *correct* driver race-free; no hardware can save a driver that
acknowledges events it never looked at.

### 10. Regression test
* `test_s3_ack_after_processing_loses_completions` — faulty driver must
  lose at least one completion in 20 bursts. The lowest per-burst loss
  rate observed with the amplifier is 50% (6/12), so the chance of this
  test failing spuriously is about 0.5²⁰ ≈ 10⁻⁶.
* `test_s3_ack_first_and_drain_loses_nothing` — correct driver: 0 lost
  bursts, 0 recoveries, 0 timeouts in 20 bursts under identical load.
