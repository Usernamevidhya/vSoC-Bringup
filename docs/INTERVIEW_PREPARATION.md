# Interview Preparation

## 1. The 60-second description

"I built a pre-silicon bring-up environment for a DMA and CRC accelerator
I designed in Verilog. The RTL runs in Verilator and is connected to QEMU
as a virtual PCIe device: QEMU forwards register accesses to the RTL over
a socket protocol, and the RTL's memory requests come back as DMA on
guest RAM. On top of that I boot ARM64 Linux through TF-A and U-Boot and
wrote the PCIe driver: coherent descriptor ring, streaming DMA, MSI with a
threaded handler, runtime PM and recovery. Then I reproduced three classic
bring-up bugs, a clock sequencing bug, a DMA ownership bug and an
interrupt acknowledge race. For each I captured the evidence from the
waveform, the RTL transaction log and the kernel trace, and wrote
regression tests. Everything is in a pytest suite of about 90 tests."

Be ready to say clearly what it is **not**: there is no physical PCIe link
and no silicon; QEMU's device is a function-call model of PCIe, and the
latency numbers describe the emulated system.

## 2. Likely questions, with answers you can back with this project

**RTL / hardware**

* *Walk me through your DMA engine's state machine.* IDLE → FETCH (six
  32-bit reads of the descriptor) → CHECK (OWN, alignment, length) →
  RD/WR per word with CRC update → write CRC → write flags (DONE, OWN
  cleared) → ADV (head++, counters, interrupt event). Errors skip ahead
  to the flags write-back, or to ADV if the descriptor was never owned.
* *Why is the flags word written last?* It is the commit. Software polls
  DONE; once it sees it, the CRC and data are already in memory. The
  driver pairs it with `dma_rmb()`.
* *How did you handle W1C vs. a simultaneous event?* Event wins:
  `next = (cur & ~w1c) | event`. Tested by `irq_set_wins`, which issues
  the W1C in the exact cycle the event fires (`peek_events()`); a mutant
  with clear-wins is caught.
* *How do you know your tests are good?* Mutation testing: 9 injected
  bugs, all caught. One survived at first and showed the watchdog test
  could not detect a missing drain state.
* *How do you model clock gating in RTL?* A clock-enable on engine flops;
  a real flow maps it to an ICG cell. Gating the clock wire with logic
  causes glitches.

**PCIe / QEMU**

* *What happens during enumeration?* Config reads via ECAM, BAR sizing
  with all-ones, address assignment, command register (memory decode, bus
  master), capabilities (MSI, PCIe). Behind a bridge, bus numbers must be
  programmed first.
* *Why non-prefetchable BAR?* Reads have side effects (status, FIFOs) and
  writes are doorbells; prefetching or merging would break them.
* *What did you learn about co-simulation?* The deadlock rule (the vCPU
  holds the BQL during MMIO, and DMA needs the main loop), and that the
  simulator's time model can hide timing bugs.

**Linux**

* *Coherent vs. streaming DMA?* See LINUX_DRIVER.md §2: ring = coherent
  (continuously shared), payloads = streaming (owned by one side at a
  time, direction-specific maintenance at map/unmap/sync).
* *Is coherent memory uncached?* Not necessarily. Coherent is a
  guarantee, not an implementation.
* *Why `dma_wmb()` and not `wmb()`?* `dma_wmb()` orders writes to coherent
  DMA memory as seen by a device, which is all that is needed between
  descriptor body and OWN; `writel()` already orders memory before the
  doorbell on arm64.
* *Top half vs. bottom half?* The hardirq reads and acks status (AON
  register), records a timestamp, wakes the thread; the thread reclaims
  descriptors and wakes waiters. `IRQF_ONESHOT` keeps the line masked
  until the thread is done.
* *What happens if the device stops responding?* Timeout → stop → prove
  idle → reset; if idle cannot be proven, fail requests with `-EIO` and
  leak the buffers rather than free memory a DMA engine might still
  write.
* *Runtime PM?* Reference-counted "device active"; the clock is gated
  after 50 ms idle; every engine access holds a reference.

**ARM boot**

* *What runs at each EL?* EL3 TF-A BL1/BL31 (PSCI stays resident), EL2
  U-Boot, Linux entered at EL2 and running at EL1 (no VHE on A57).
  Verified with GDB reading PSTATE at three breakpoints.
* *Why GICv3?* MSI needs the ITS. TF-A had to be built with the GICv3
  driver; with the default GICv2 driver BL31 asserted, and the CPU was
  found in `plat_panic_handler` through the QEMU monitor.

## 3. Debugging stories (STAR format)

**Clock sequencing (scenario 1a).** *Situation:* the driver probe
"succeeded" but the engine registers read all-ones. *Task:* find out why.
*Action:* compared the RTL transaction logs: the reset request came one
register access after the clock enable, before the PLL had locked, so the
reset was ignored and the engine never left reset. *Result:* the driver
now polls PLL_LOCK and RST_DONE and reads back its ring configuration.
Along the way I found that my co-simulation's time model made the bug
appear never, then only in 3 of 5 runs. I changed the PLL to advance with
bus activity, and it reproduced in 6 of 6.

**Lost interrupt (scenario 3).** *Situation:* occasional 2-second stalls
at the end of DMA bursts. *Action:* RTL log and waveform showed a
completion arriving while the status bit was still set (no new MSI), then
the driver's ack-all write erasing it. *Result:* ack in the hardirq, only
the bits read, then drain until empty. 21 of 32 bursts lost a completion
before the fix, 0 of 32 after, with identical load.

**Silent data corruption (scenario 2).** *Situation:* data was correct in
all tests, but DMA-API debug reported a direction mismatch. *Action:*
forced bounce buffering with `swiotlb=force`; the CPU then read the poison
pattern (CRC `0x4a9d36c6` = CRC of 4096 × `0xA5`). *Result:* unmap before
reading; zero DMA-API errors.

## 4. Numbers you can quote (all measured, all from logs)

| Fact | Value | Source |
|---|---|---|
| RTL size | 663 lines of Verilog, 678 flip-flops after Yosys generic synthesis | `logs/yosys_stat.txt` |
| RTL tests | 22 Verilator + 23 Icarus checks, 9/9 mutants killed | `logs/rtl_tests.log`, `logs/mutation_check.log` |
| Regression | 91 tests passing (`make test`) | `logs/test_report.md` |
| Boot | TF-A → U-Boot → Linux 6.18.67 to shell in under 2 s of wall time on the build machine | `logs/boot_tfa_boot_info.log` |
| Scenario 3 | 21/32 bursts lost a completion with the bug, 0/32 with the fix | `logs/faultlab/evidence/` |

Do not quote throughput or latency as hardware performance: the emulated
path costs two socket round trips per 32-bit word.

## 5. Questions to ask them back
* How does your team co-simulate RTL with software before silicon (FPGA
  prototypes, emulators like Palladium/Zebu, virtual platforms)?
* Where do bring-up bugs usually come from in your experience: firmware
  sequencing, drivers, or hardware errata?
