# Learning Guide

This guide walks through the project from the bottom of the stack (the
Verilog) to the top (the user-space tool). Each module is explained in
the same six parts: what it does, why it exists, how it connects to the
rest, the decisions that matter, questions an interviewer may ask, and
how to debug it. A short "concepts" section first covers the ideas the
whole stack relies on.

Suggested order of reading the code alongside this guide:
`rtl/vsoc_dma_pkg.vh` → `rtl/vsoc_dma_accel.v` → `sim/main.cpp` →
`qemu/hw/misc/vsoc_pci.c` → `sim/vsoc_bridge.cpp` → `driver/vsoc_pcie.c`
→ `userspace/vsoc_test.c` → `docs/fault-lab/`.

---

## Part A — Concepts

### A1. MMIO: registers as memory addresses
A peripheral exposes registers at physical addresses. The CPU reads and
writes them with ordinary load/store instructions, which the interconnect
routes to the device instead of RAM. In Linux these go through
`ioremap`/`pcim_iomap_region` (to get a virtual address) and
`readl`/`writel` (32-bit accesses with the right ordering barriers).
Registers are not memory: reading can have side effects, writing the
same value twice can mean two different things (a doorbell), and a W1C
bit is cleared by writing **1**.

### A2. PCI/PCIe enumeration
At boot, firmware or the OS walks the PCI tree through *configuration
space* (on ARM: ECAM, a memory-mapped window where address bits encode
bus/device/function). For each device it reads vendor/device IDs and
sizes each BAR (Base Address Register) by writing all-ones and reading
back which bits stick. It then assigns addresses and enables memory
decoding and bus mastering. A *bridge* (here the root port) only forwards
to buses behind it once its secondary-bus number is programmed. Our qtest
showed exactly that: bus 1 read all-ones until then.

### A3. DMA and bus mastering
DMA lets a device read and write RAM itself. The device needs a *bus
address*. The OS's DMA API produces that address and handles whatever
sits between device and RAM (IOMMU, bounce buffers, cache maintenance).
"Bus master enable" in the PCI command register is the switch that allows
a device to initiate transactions at all.

### A4. Descriptor rings
Instead of programming one transfer at a time through registers, software
writes *descriptors* (source, destination, length, flags) into a ring
buffer in RAM and tells the device "there is more up to index N" with one
register write (the *doorbell*). The device walks the ring and marks each
descriptor done. Two indices define the ring: the producer (TAIL, software)
and the consumer (HEAD, hardware). One slot is always kept empty so that
"full" and "empty" can be told apart.

### A5. Ownership and memory ordering
Each descriptor and each buffer has exactly one owner at a time. Ownership
moves with a single write that happens **last**: software fills the
descriptor, then sets OWN; hardware writes the CRC, then the flags with
DONE. Because CPUs and interconnects may reorder writes, the code needs
*barriers* to make "last" true for the other side: `dma_wmb()`/`dma_rmb()`
for coherent memory, and the implicit barrier in `writel()` before a
doorbell.

### A6. Interrupts: level, edge, MSI
A *level* interrupt is a wire held high while something is pending. An
*MSI* is a memory write the device sends, which the interrupt controller
(here the GICv3 ITS) turns into an interrupt; it behaves like an *edge*,
a one-off event. With edges you must be careful never to clear an event
you have not processed, because no second edge will come. That is the
whole of fault-lab scenario 3.

### A7. Clocks, resets and power domains
A block cannot do anything without a running clock, and a synchronous
reset only acts on clock edges. Real SoCs gate clocks to save power,
using *clock-enable* style gating cells rather than logic on the clock
wire. Anything that must work while a block is gated (the register that
turns the clock back on, the interrupt status) lives in an *always-on*
domain. Turning a clock on is a request; the PLL needs time to lock.

### A8. ARM exception levels
EL3 is the secure monitor (TF-A BL31, PSCI). EL2 is the hypervisor level
(U-Boot here; KVM in general). EL1 is the OS kernel, and EL0 is user
space. Firmware boots at the highest level and drops down with `eret`.

---

## Part B — Modules

### B1. RTL: `rtl/vsoc_dma_accel.v`
**What.** A DMA engine with a CRC-32 unit: CSR slave port, memory master
port, descriptor FSM, interrupt controller, fault injectors.

**Why.** It is the "silicon" under test. Everything above it exists to
bring it up correctly.

**Interactions.** Its CSR port is driven by the Verilator testbench or by
QEMU MMIO via the bridge; its memory port is answered by a C++ memory
model or by guest RAM via QEMU.

**Key decisions.**
* Always-on vs. engine domain; clock *enable* (`eng_ce`), not a gated clock.
* Engine state machine (`STATUS[7:4]`): IDLE → FETCH (6 words) → CHECK →
  RD/WR loop → (DELAY) → WB_CRC → WB_FLAGS → ADV; errors go to WB_FLAGS
  (if the descriptor was owned) or straight to ADV; DRAIN discards an
  in-flight response after a watchdog abort.
* CRC unrolled for one 32-bit word per cycle; matches `zlib.crc32`.
* Interrupt rules: event beats W1C; MSI on pending 0→1 and re-sent on
  ack/unmask while pending.
* Valid/ready handshakes on both memory channels, one transaction
  outstanding.

**Interview questions.**
* Why can't the CLK_RST register be in the gated domain?
* What happens if software and hardware set and clear an IRQ bit in the same cycle?
* Why write the flags word last?
* How do you make sure a stale memory response after a reset is not consumed?
* What does "synthesizable" mean, and how did you check it? (Yosys, `check -assert`, no latches.)

**Debugging.** Each Verilator test writes `waveforms/<test>.vcd`; open it
in GTKWave and add `state`, `mem_req_*`, `irq_status`, `msi_req`.
`STATUS[11:8]` tells you the error code; `CLK_RST.GATED_ACCESS` tells you
someone touched the engine while it was gated.

### B2. Verification: `sim/main.cpp`, `rtl/vsoc_dma_accel_tb.v`, `tests/rtl/`
**What.** 22 Verilator tests (C++), a Verilog testbench for Icarus (23
checks), simulation assertions, lint, synthesis and mutation testing.

**Why.** "It passes" is meaningless unless the tests would *fail* on a
broken design. The mutation check injects nine realistic bugs and
requires every one to be caught. It found one gap: the watchdog test
could not detect a missing drain state until the test restarted the
engine immediately and used different addresses.

**Key decisions.** Reference CRC from zlib (independent of the RTL);
randomized memory latency; `peek_events()` to hit the exact cycle of a
hardware event; two simulators.

**Interview questions.** What is mutation testing? Why use a second
simulator? What does an assertion add over a directed test? (Both caught
`no_drain`: the test through stale data, the assertion through a
protocol violation.)

**Debugging.** `sim/build/vsoc_sim <test>` runs one test; failures print
the cycle number. Then open that test's VCD at that cycle.

### B3. QEMU device: `qemu/hw/misc/vsoc_pci.c`
**What.** A QEMU PCIe endpoint with BAR0, MSI and INTx, whose behaviour
is entirely provided by the RTL through the bridge.

**Why.** Linux needs a PCI device it can enumerate, map and receive
interrupts from. QEMU provides the machine, config space and memory; the
RTL provides the behaviour.

**Key decisions.** `pci_dma_read/write` (honours bus mastering);
all-ones on simulator loss; reset forwarded to the RTL; trace events and
QOM statistics for observability.

**Interview questions.** What is the BQL and why does it matter here?
Why is the BAR non-prefetchable? What does `msi_notify()` actually do on
an ARM `virt` machine? (It performs the MSI write; the GICv3 ITS
translates it into an LPI.)

**Debugging.** `-trace 'vsoc_*'`, QMP `qom-get` on `stat-*`, and the
qtest tests in `tests/qemu`, which need no guest OS at all.

### B4. Bridge: `sim/vsoc_bridge.cpp`
**What.** A server process that clocks the RTL and translates between the
RTL ports and QEMU's messages.

**Key decisions.** Clock only while there is work; keep serving MMIO
while DMA is outstanding (deadlock rule); sequence numbers so a reply to
a request from before a reset is discarded; optional cycle-stamped log
and VCD.

**The lesson about time.** The guest and the RTL share no clock. A
simulator that runs freely between two guest accesses advances by an
amount that depends on host load, so a timing bug can be invisible,
or appear in some runs and not others. Fault-lab scenario 1 went from
"never" (16-cycle PLL) to "3 of 5 runs" (4096 cycles) to "every run" once
the PLL counter advanced with bus activity instead of freely. When a
simulation result looks too good, or flaky, check its time model.

**Debugging.** `--log -` prints every transaction with its cycle;
`--vcd` gives the waveform of the co-simulation itself.

### B5. Boot chain: TF-A, U-Boot, Linux (`boot/`, `scripts/build_boot_chain.sh`)
**What.** Firmware and kernel for QEMU `virt`, plus an initramfs whose
`/init` can run a named test and power off.

**Key decisions.** GICv3 (needed for the ITS), Cortex-A57 (no VHE, so
Linux really runs at EL1), QEMU-generated device tree, `allnoconfig` plus
a verified fragment, U-Boot script at `${scriptaddr}`.

**Interview questions.** What runs at EL3 after boot? (BL31: PSCI, so
CPU on/off and system off go through it.) Why does the endpoint not
appear in the device tree? Why did TF-A hang? (GICv2 driver on a GICv3
machine.)

**Debugging.** Serial logs in `logs/boot_*.log`; for a firmware hang, use
the QEMU monitor (`info registers`) to find the PC, map it with `nm` or
`addr2line`, then build with `DEBUG=1`; GDB on `-gdb tcp::PORT -S`.

### B6. Driver: `driver/vsoc_pcie.c`
See [LINUX_DRIVER.md](LINUX_DRIVER.md). The ideas worth being able to
explain without notes:
* probe order, and why read-back after programming matters
* coherent vs. streaming DMA, mapping directions, when the CPU may touch a buffer
* `dma_wmb`/`dma_rmb` and why `writel` needs no extra barrier for the doorbell
* hardirq vs. threaded handler; ack-first-then-drain
* why recovery must prove the device idle before freeing anything
* runtime PM references

### B7. User-space tool: `userspace/vsoc_test.c`
Exercises every interface and checks results three ways (CRC of the data
sent, computed here; CRC of the data received, computed by the driver;
CRC from the hardware). Each command returns non-zero on failure, so it
doubles as a test program inside the guest.

### B8. Fault lab: `docs/fault-lab/`
Three bugs that each teach one rule:
1. Wait for the hardware to say it is ready (PLL lock, reset done) and
   hold a runtime-PM reference while touching it.
2. Never read a DMA buffer the device still owns; use the mapping's
   direction to hand it back.
3. Acknowledge interrupts before processing, acknowledge only what you
   saw, and drain until nothing is left.

---

## Part C — Debugging toolbox used in this project

| Tool | Used for | Example |
|---|---|---|
| Verilator VCD + GTKWave / `scripts/vcd_plot.py` | RTL behaviour cycle by cycle | `docs/img/s3_bug.png` |
| RTL assertions | protocol invariants at every cycle | one outstanding transaction |
| bridge `--log` | hardware-side view of MMIO, DMA, MSI with cycle stamps | scenario 1a timeline |
| QEMU `-trace`, QMP | device model view | DMA counts in `tests/qemu` |
| QEMU monitor | PC of a hung CPU | TF-A `plat_panic_handler` |
| GDB on the gdbstub | breakpoints in firmware/kernel, PSTATE | EL3 → EL2 → EL1 |
| `dmesg` | driver messages, DMA-API warnings | scenario 2 |
| ftrace tracepoints, `function_graph` | kernel-side timeline, call trees | scenario 1b, 3 |
| `CONFIG_DMA_API_DEBUG` | wrong directions, leaks, double unmaps | scenario 2 |
| `swiotlb=force` | make ownership bugs visible on a coherent machine | scenario 2 |
| mutation testing | find holes in the tests themselves | `no_drain` |
