# vSoC-Bringup — Architecture

> **Scope statement.** This is a *pre-silicon, software-emulated* integration
> environment. The "PCIe device" is a QEMU virtual endpoint whose behaviour is
> computed by a Verilator model of custom RTL. There is no physical PCIe link,
> no SerDes, no real silicon. Everything below is written so that each claim can
> be checked by running the project.

Status of this document: **as built** (all milestones complete). It began
as the Milestone 1 design baseline; §12 lists every place where
implementation changed the original design, and why.

---

## 1. System overview

```mermaid
flowchart TB
    subgraph GUEST["QEMU guest: ARM64 'virt' machine, cortex-a57"]
        direction TB
        TFA["TF-A BL1/BL2/BL31<br/>EL3"] --> UB["U-Boot<br/>EL2"]
        UB --> LNX["Linux kernel<br/>EL1 (drops from EL2 itself)"]
        LNX --> DRV["vsoc_pcie.ko<br/>PCI driver + /dev/vsoc0"]
        APP["vsoc_test (user space)"] -->|ioctl / read / poll / mmap| DRV
    end

    subgraph QEMU["QEMU process (host)"]
        DEV["vsoc-pci device model<br/>config space, BAR0, MSI"]
        RAM[("guest RAM")]
    end

    subgraph SIM["Verilator process (host)"]
        BR["bridge server (C++)"] --> RTL["vsoc_dma_accel.v<br/>(Verilated)"]
    end

    DRV -- "readl/writel to BAR0" --> DEV
    DEV -- "MMIO socket (sync request/reply)" --> BR
    BR -- "DMA + IRQ socket (async)" --> DEV
    DEV -- "pci_dma_read/write" --> RAM
    DEV -- "msi_notify()" --> LNX
```

| Layer | Component | Responsibility |
|---|---|---|
| Hardware IP | `rtl/vsoc_dma_accel.v` | CSRs, reset/clock control, descriptor-ring DMA engine, CRC-32, interrupts, fault injection |
| Simulation | `sim/` (Verilator + C++) | Clocks the RTL; standalone tests; in M3 also the bridge server |
| Device model | `qemu/hw/misc/vsoc_pci.c` | PCI identity, BAR0, MSI capability; forwards MMIO to the RTL, performs the RTL's DMA on guest RAM |
| Firmware | TF-A, U-Boot | EL3 secure monitor; EL2 bootloader that loads Linux |
| OS | Linux (pinned LTS) | PCI enumeration, GICv3 + ITS (MSI), DMA mapping API |
| Driver | `driver/vsoc_pcie.c` | Probe, reset/clock bring-up, DMA ring, MSI handler, char device, debugfs |
| User space | `userspace/vsoc_test.c` | CLI that exercises every driver feature |

---

## 2. Corrections made to the original specification

Each row is a place where the original prompt, implemented literally, would
produce a design that is wrong, untestable, or misleading.

| # | Original assumption | Problem | Decision |
|---|---|---|---|
| 1 | `VSOC_CLK_RST` lives in the same block it gates | If the register that turns the clock on is itself clock-gated, software can never turn it back on | Split the IP into an **always-on domain** (ID, CLK_RST, IRQ, FAULT_INJ, SCRATCH) and an **engine domain** gated by a clock *enable* |
| 2 | Clock gating implemented by gating the clock wire | Gating `clk` with logic in RTL creates glitches and is not how gating is modelled pre-synthesis | Model as a synchronous clock-enable (`eng_ce`). A real flow would map it to an ICG cell |
| 3 | Only a CSR slave interface | A DMA engine must *initiate* memory reads/writes | Add a **bus-master memory port** (request/response handshake) |
| 4 | Descriptor format left open | Address width, alignment and ownership rules decide whether the driver is correct | 32-byte descriptor, 64-bit addresses, explicit OWN/DONE protocol (§4) |
| 5 | `HEAD_PTR`/`TAIL_PTR` meaning undefined | Addresses vs. indices, wrap, full vs. empty are ambiguous | Indices; ring length a power of two; one slot always empty |
| 6 | 64-bit ring base written as two 32-bit registers | Not atomic; engine could see half-updated base | `RING_BASE_*` and `RING_LEN` writable **only while `RUN=0`** |
| 7 | One global `CRC_RESULT` | Several descriptors completing back-to-back overwrite it before software reads it | CRC also written into **each descriptor**; `CRC_RESULT` kept as "last completed" debug view |
| 8 | W1C interrupts with no priority rule | Same-cycle "set" and "clear" is a classic lost-interrupt bug | **Set wins**: `next = (cur & ~w1c) \| event` |
| 9 | MSI treated like a level interrupt | MSI is a message (edge-like). A bit that stays set never re-fires | MSI is sent on each new unmasked 0→1 status transition, and again on unmask if anything is pending (§5) |
| 10 | `CONFIG_DMADEVICES`, `CONFIG_DMA_ENGINE` required | Those enable the *dmaengine framework* for writing DMA-controller providers. A bus-mastering PCI device only consumes the **DMA mapping API** | Not required. Needed: `PCI_HOST_GENERIC`, `PCI_MSI`, `ARM_GIC_V3_ITS`, `MODULES`, `DMA_API_DEBUG` (§7) |
| 11 | Custom device tree for the PCIe device | PCI devices are discovered by enumeration, not by device tree; QEMU `virt` already generates a correct DT with the PCIe host bridge | Use QEMU's generated DT. Dump it with `-machine dumpdtb=` for documentation |
| 12 | "Linux runs at EL1" | True only if the CPU lacks VHE. With `-cpu max` (ARMv8.1+ VHE) Linux stays at EL2 | Use `-cpu cortex-a57` (ARMv8.0, no VHE): TF-A EL3 → U-Boot EL2 → Linux enters at EL2, installs its hyp stub, runs the kernel at EL1 |
| 13 | Scenario 2 "DMA coherency failure" | QEMU models DMA as cache-coherent; a missing cache flush never corrupts data | Boot with `swiotlb=force`. Streaming DMA then goes through bounce buffers, so a missing `dma_sync_*` really returns stale data, and `DMA_API_DEBUG` reports the ownership violation |
| 14 | Device named `tesla_vsoc_pci` | Implies an affiliation the project does not have | `vsoc-pci`, vendor ID 0x1234 (QEMU's reserved experimental ID) |

---

## 3. Register map (BAR0, 4 KiB, 32-bit accesses only)

Domain **AON** = always-on (readable/writable whenever the device is out of
power-on reset). Domain **ENG** = engine domain, only accessible while the
engine clock is enabled (`CLK_EN=1`, `PLL_LOCK=1`, fault `CLKGATE_FORCE=0`).

| Off | Name | Dom | Access | Reset | Description |
|---|---|---|---|---|---|
| 0x00 | `VSOC_ID_VER` | AON | RO | `0x5643_0100` | [31:16] ID `"VC"`, [15:8] major 1, [7:0] minor 0 |
| 0x04 | `VSOC_CLK_RST` | AON | mixed | `0x0000_0000` | see below |
| 0x08 | `VSOC_CTRL` | ENG | RW | `0x0000_0000` | [0] `RUN`, [1] `WDOG_EN`, [31:16] `WDOG_TIMEOUT` (units of 16 cycles) |
| 0x0C | `VSOC_STATUS` | ENG | RO | `0x0000_0001` | [0] `IDLE`, [1] `BUSY`, [2] `HALTED` (stopped on error), [7:4] engine FSM state, [11:8] last error code |
| 0x10 | `VSOC_IRQ_STATUS` | AON | W1C | `0x0` | [0] `DONE`, [1] `ERR`, [2] `WDOG` |
| 0x14 | `VSOC_IRQ_MASK` | AON | RW | `0x7` | same bits; **1 = masked**. All masked out of reset |
| 0x18 | `VSOC_RING_BASE_LO` | ENG | RW* | `0x0` | [31:5] base address; [4:0] read as 0 (32-byte aligned) |
| 0x1C | `VSOC_RING_BASE_HI` | ENG | RW* | `0x0` | base address [63:32] |
| 0x20 | `VSOC_RING_LEN` | ENG | RW* | `0x0` | number of descriptors; power of two, 2..1024 |
| 0x24 | `VSOC_TAIL_PTR` | ENG | RW | `0x0` | software producer index (doorbell) |
| 0x28 | `VSOC_HEAD_PTR` | ENG | RO | `0x0` | hardware consumer index |
| 0x2C | `VSOC_CRC_RESULT` | ENG | RO | `0x0` | CRC-32 of the last completed descriptor |
| 0x30 | `VSOC_FAULT_INJ` | AON | RW | `0x0` | see below |
| 0x34 | `VSOC_SCRATCH` | AON | RW | `0x0` | *(addition)* free register for bus read/write tests |
| 0x38 | `VSOC_DONE_COUNT` | ENG | RO | `0x0` | *(addition)* total descriptors completed since reset; used by the race scenario |

`RW*` = writes are ignored while `CTRL.RUN = 1` (correction #6).

**`VSOC_CLK_RST` (0x04)**

| Bit | Name | Access | Meaning |
|---|---|---|---|
| 0 | `CLK_EN` | RW | Request the engine clock |
| 1 | `SOFT_RST` | W1S, self-clearing | Pulse a reset of the engine domain |
| 8 | `PLL_LOCK` | RO | Engine clock is stable. Rises `PLL_LOCK_CYCLES` after `CLK_EN` (RTL parameter: 16 in unit tests, 64 in the QEMU co-simulation build, where it advances with bus activity); reads 0 as soon as `CLK_EN` is cleared |
| 9 | `RST_DONE` | RO | Engine-domain reset sequence finished |
| 16 | `GATED_ACCESS` | W1C, sticky | Set when software touched an ENG register while the engine clock was off |

**`VSOC_FAULT_INJ` (0x30)** — test-only fault controls, always reachable.

| Bit(s) | Name | Effect |
|---|---|---|
| 0 | `CLKGATE_FORCE` | Engine clock forced off regardless of `CLK_EN` (Scenario 1) |
| 1 | `DELAY_DONE` | Wait `DELAY` × 16 cycles before each descriptor write-back (widens Scenario 3's race window) |
| 2 | `CRC_CORRUPT` | Flip bit 0 of each computed CRC |
| 3 | `DROP_IRQ` | Suppress MSI messages (status bits still set) |
| 4 | `BUS_STALL` | Hold each memory request for `STALL` cycles (trips the watchdog) |
| 15:8 | `DELAY` | Delay amount for `DELAY_DONE` |
| 23:16 | `STALL` | Stall amount for `BUS_STALL` |

**Clock-gated access behaviour.** An ENG read while the engine clock is off
returns `0xFFFF_FFFF`; an ENG write is dropped. Both set `GATED_ACCESS`. This
deliberately mirrors what a Linux driver sees on real PCIe when a completer
fails a read (all-ones). On some real SoCs the same mistake hangs the
interconnect instead; that difference is stated in Scenario 1's report.

---

## 4. DMA descriptor and ring

### 4.1 Descriptor (32 bytes, little-endian, 32-byte aligned)

| Off | Field | Written by | Notes |
|---|---|---|---|
| 0x00 | `src_addr[63:0]` | SW | bus (DMA) address, 4-byte aligned |
| 0x08 | `dst_addr[63:0]` | SW | bus address, 4-byte aligned |
| 0x10 | `len[31:0]` | SW | bytes; multiple of 4; 4 .. 65536 |
| 0x14 | `flags[31:0]` | SW then HW | [0] `OWN`, [1] `IOC`, [2] `DONE`, [7:4] `ERR` code |
| 0x18 | `crc32[31:0]` | HW | CRC-32 of the bytes copied |
| 0x1C | reserved | — | must be 0 |

Error codes (`flags[7:4]` and `STATUS[11:8]`):
`0` none, `1` not owned (OWN=0 at fetch), `2` bad alignment, `3` bad length,
`4` bus error on a memory access, `5` watchdog timeout, `6` bad ring config.

Addresses are **bus addresses produced by the Linux DMA API**
(`dma_addr_t`), never CPU physical addresses and never virtual addresses.
On this platform they happen to be equal to guest-physical addresses unless
`swiotlb` bounces them; the driver must not rely on that.

### 4.2 Ring and ownership protocol

```
 ring (RING_LEN = 8)          HEAD = next descriptor hardware will process
 +---+---+---+---+---+---+---+---+     TAIL = next slot software will fill
 | D | D | O | O | O | . | . | . |     ring is EMPTY when HEAD == TAIL
 +---+---+---+---+---+---+---+---+     ring is FULL  when (TAIL+1) % LEN == HEAD
           ^HEAD       ^TAIL           D = done (SW may reclaim), O = owned by HW
```

Software submits:
1. Fill `src`, `dst`, `len`, clear `crc`, set `flags = IOC` (OWN still 0).
2. `dma_wmb()` — descriptor body must be visible to the device before ownership.
3. Set `flags |= OWN`.
4. `writel(new_tail, TAIL_PTR)` — on arm64 `writel()` is ordered after earlier
   normal-memory writes (it contains a `wmb`-class barrier), so no extra barrier.

Hardware processes descriptor at `HEAD` while `HEAD != TAIL`:
1. Read the descriptor. If `OWN = 0` → error 1 (software protocol bug).
2. Validate alignment/length → errors 2/3.
3. Copy `len` bytes word-by-word `src → dst`, updating CRC-32.
4. Write `crc32` field, **then** write `flags` with `OWN=0, DONE=1, ERR`.
   The flags write is the *commit*: once software sees `DONE`, the CRC and the
   destination data are already in memory.
5. `HEAD ← (HEAD+1) mod LEN`, `DONE_COUNT++`, raise `IRQ_STATUS.DONE` if `IOC`.
6. On any error: write back flags with the error, advance `HEAD`, raise
   `IRQ_STATUS.ERR`, set `STATUS.HALTED` and stop. Software recovers by
   writing `RUN=0`, fixing the ring, then `RUN=1`.

Software reclaims (in the threaded IRQ handler): walk from its own
`clean` index while `flags & DONE`; `dma_rmb()` before reading `crc32`/data;
`dma_unmap`/`dma_sync_*_for_cpu` the payload buffers; complete the request.
The descriptor `DONE` bit, not the `HEAD_PTR` register, is the source of
truth (reading `HEAD_PTR` costs an MMIO round trip and races the engine).

### 4.3 CRC-32

IEEE 802.3 CRC-32, reflected polynomial `0xEDB88320`, init `0xFFFFFFFF`,
final XOR `0xFFFFFFFF`, bytes fed LSB-first in little-endian order. This is
exactly `zlib.crc32()` in Python, which the tests use as the reference model.
The RTL processes one 32-bit word per cycle (four byte steps unrolled).

---

## 5. Interrupt architecture

```mermaid
sequenceDiagram
    participant RTL as RTL engine
    participant ST as IRQ_STATUS (W1C)
    participant Q as QEMU vsoc-pci
    participant GIC as GICv3 ITS
    participant TH as Linux top half
    participant BH as Linux IRQ thread

    RTL->>ST: event (DONE) — set wins over same-cycle W1C
    ST->>Q: new unmasked 0→1 edge → irq message on socket
    Q->>GIC: msi_notify(vector 0)
    GIC->>TH: LPI
    TH->>ST: s = readl(IRQ_STATUS)
    TH->>ST: writel(s, IRQ_STATUS)  (ack exactly the bits read)
    TH-->>BH: return IRQ_WAKE_THREAD (s==0 → IRQ_NONE, counted as spurious)
    BH->>BH: reclaim every descriptor with DONE=1, loop until none
    BH-->>BH: wake_up(waitqueue) → poll()/read() in user space
```

Rules that make this race-free:

* **Hardware:** an MSI is sent when an unmasked status bit goes 0→1, and when
  software unmasks a bit that is already pending. A bit that stays set does
  not produce more messages — that is what "edge" means.
* **Software:** acknowledge *before* processing, acknowledge only the bits
  read (never `0xFFFFFFFF`), and drain descriptors in a loop. A completion that
  lands after the ack either re-sets the bit (new MSI) or is found by the loop.
  Scenario 3 reproduces what happens when these rules are broken.
* Top half does only MMIO + bookkeeping (no sleeping); descriptor reclaim and
  DMA unmapping run in the IRQ thread (`request_threaded_irq`).

---

## 6. QEMU ↔ Verilator bridge

**Choice: separate Verilator process, two UNIX-domain sockets.**

| Socket | Direction | Pattern | Messages |
|---|---|---|---|
| `mmio` | QEMU → sim | synchronous request/reply | `READ(addr)` → `data`; `WRITE(addr,data)` → `ack` |
| `event` | sim → QEMU | asynchronous | `DMA_RD(addr,len)` → data; `DMA_WR(addr,data)` → status; `IRQ(vector)` |

Why not link the Verilated model into QEMU directly? It would be faster, but a
separate process (a) keeps QEMU's C build free of Verilator's C++ runtime,
(b) lets the RTL run its own clock loop, and (c) matches how co-simulation
frameworks are actually structured — the SimBricks project uses the same
QEMU-plus-RTL-simulator-over-IPC split. Shared memory + eventfd would be
faster still but adds a lock-free ring protocol on both sides; the socket
version is simpler to debug and fast enough for a few-KiB transfers.
Measured cost: every 32-bit DMA word is one round trip through the event
channel and QEMU's main loop. A 64 KiB copy takes about 0.9 s of wall
time in the guest (`logs/boot_tfa_driver.log`), dominated by IPC; this is
listed as a limitation, not a property of the design.

**Deadlock rule.** A vCPU thread doing an MMIO access holds QEMU's global
lock (BQL) while it waits for the `mmio` reply. DMA requests are serviced by
QEMU's main loop, which needs that same lock. Therefore the simulator must
answer `mmio` requests **even while one of its own DMA requests is pending**.
The RTL makes this possible because the CSR port and the memory port are
independent; the sim polls both sockets. A doorbell write returns as soon as
`TAIL_PTR` is latched — it never waits for the DMA it triggers.

**DMA in QEMU** uses `pci_dma_read()/pci_dma_write()`. These go through the
device's bus-master address space, so if the driver forgets `pci_set_master()`
the transfer genuinely fails (returned as error code 4 in the descriptor).

**PCI identity** (as enumerated by the guest, see `docs/QEMU_INTEGRATION.md`): vendor `0x1234`, device `0x5643`,
revision `0x01`, class `0x0880` (system peripheral / other), BAR0 32-bit
non-prefetchable memory 4 KiB, one MSI vector (64-bit capable).

---

## 7. Boot chain

```mermaid
flowchart LR
    BL1["TF-A BL1<br/>EL3, ROM/flash"] --> BL2["TF-A BL2<br/>EL3/S-EL1"]
    BL2 --> BL31["TF-A BL31<br/>EL3 runtime (PSCI)"]
    BL31 --> UB["U-Boot (BL33)<br/>EL2 non-secure"]
    UB -->|booti Image initrd fdt| LX["Linux head.S<br/>enters at EL2"]
    LX -->|no VHE on A57:<br/>install hyp stub, eret| K["kernel at EL1"]
```

Build order (each stage must boot before the next is added):

1. **Direct boot**: `qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a57
   -kernel Image -initrd initramfs` — QEMU's built-in loader enters Linux at EL1.
2. **U-Boot** as `-bios`, loading the kernel → Linux enters at EL2 if
   `virtualization=on`.
3. **TF-A + U-Boot**: `-M virt,secure=on,virtualization=on`, TF-A `PLAT=qemu`
   with U-Boot as BL33, packed into a flash image.

Machine: `virt`, `gic-version=3` (its ITS turns the device's MSI memory
writes into LPIs; with GICv2 QEMU would use the simpler GICv2m frame instead —
GICv3/ITS is chosen because it is what current ARM server/automotive SoCs use), 512 MiB RAM, 2 vCPUs, PL011 UART console, generic ECAM PCIe host
bridge. Device tree: generated by QEMU; never hand-written.

Kernel: Linux 6.18.67, the newest longterm series in December 2026.
Configuration: `allnoconfig` plus the fragment `boot/configs/vsoc_virt.config`
(45 options), which builds in about 3 minutes instead of over an hour for
`defconfig`. Required options:

```
CONFIG_PCI  CONFIG_PCI_HOST_GENERIC  CONFIG_PCI_MSI  CONFIG_ARM_GIC_V3_ITS
CONFIG_MODULES  CONFIG_MODULE_UNLOAD  CONFIG_SERIAL_AMBA_PL011_CONSOLE
CONFIG_BLK_DEV_INITRD  CONFIG_RD_GZIP  CONFIG_PM  CONFIG_DEBUG_FS  CONFIG_DMA_API_DEBUG
CONFIG_FTRACE  CONFIG_FUNCTION_TRACER  CONFIG_FUNCTION_GRAPH_TRACER  CONFIG_TRACEPOINTS
```

`CONFIG_DMADEVICES` / `CONFIG_DMA_ENGINE` are intentionally **not** required
(correction #10). Every option is verified present in the built `.config`
by `scripts/build_boot_chain.sh`, not assumed.

---

## 8. Linux driver design (summary; detail in `LINUX_DRIVER.md`, M5)

* `probe`: `pcim_enable_device` → `pcim_iomap_regions(BAR0)` → check
  `ID_VER` → `dma_set_mask_and_coherent(DMA_BIT_MASK(64))` (fall back to 32)
  → `pci_set_master` → clock/reset bring-up (set `CLK_EN`, poll `PLL_LOCK`
  with `readl_poll_timeout`, pulse `SOFT_RST`, poll `RST_DONE`) →
  `pci_alloc_irq_vectors(1,1,PCI_IRQ_MSI)` → `request_threaded_irq` →
  `dma_alloc_coherent` for the ring → program ring → unmask → `RUN=1` →
  register char device and debugfs.
* **Coherent vs streaming.** The ring is shared continuously by CPU and device
  → *coherent* allocation (`dma_alloc_coherent`). Coherent means "both sides
  see each other's writes without explicit sync calls" — on arm64 it may be
  cached memory on a coherent interconnect, or uncached on a non-coherent
  one; the driver must not assume either. Payload buffers are owned by one
  side at a time → *streaming* mappings (`dma_map_single` with a direction),
  with `dma_sync_single_for_cpu/device` marking ownership hand-offs.
* `ioctl(VSOC_IOC_COPY)`: copy a user buffer through the engine and return the
  CRC. `read()`/`poll()`: completion event records. `mmap()`: read-only view
  of the coherent descriptor ring via `dma_mmap_coherent` (only valid for
  memory from `dma_alloc_coherent`).
* debugfs `/sys/kernel/debug/vsoc0/`: transfers, bytes, irqs, errors,
  spurious irqs, register snapshot, IRQ latency min/avg/max.
* runtime PM gates the engine clock when idle; timeout recovery never
  frees buffers a possibly-busy engine could still write.
* `fault_lab=1..4` selects one deliberately wrong code path for the
  fault lab. Full description: `docs/LINUX_DRIVER.md`.

---

## 9. Fault lab mapping

| Scenario | Injected via | Real mechanism it exposes |
|---|---|---|
| 1a. Clock sequencing | `fault_lab=1`: reset requested before `PLL_LOCK` | engine never leaves reset, reads `0xFFFFFFFF`; fix = poll `PLL_LOCK`, `RST_DONE`, read back |
| 1b. Runtime PM | `fault_lab=4`: register dump without a PM reference | autosuspend gated the clock; fix = `pm_runtime_resume_and_get()` |
| 2. DMA ownership | Driver variant that reads the payload without `dma_sync_single_for_cpu`/`dma_unmap`, booted with `swiotlb=force` | Bounce-buffer staleness + `DMA_API_DEBUG` warnings — a genuine Linux behaviour, not a staged one |
| 3. IRQ race | `fault_lab=3`: ack `0xFFFFFFFF` after processing; 63 back-to-back descriptors; `irq_thread_work_us` widens the window for both variants | Lost completion → waiter times out; fix = ack-read-bits-first + drain loop |

---

## 10. Resources (measured)

Measured on the reference build machine (2 vCPU, 7.8 GB RAM, Ubuntu 24.04):

| Step | Wall time | Disk |
|---|---|---|
| fetch all sources (shallow clones) | a few minutes, network-bound | ~2.7 GB (Linux alone 2.0 GB) |
| QEMU 11.1.4, `aarch64-softmmu` only | 4 min 7 s | 435 MB build dir |
| Linux 6.18.67 (`allnoconfig` + fragment) | 3 min 1 s | boot/build total 278 MB |
| U-Boot + TF-A + BusyBox + pciutils | under 2 min together | (included above) |
| **total** | | **about 3.4 GB** sources + builds |
| RTL lint + Icarus + Yosys + Verilator build | under 1 min | small |
| `make test` (91 tests incl. ~30 guest boots) | about 1 min | logs ~10 MB |

On a 4-thread Core i3 laptop under WSL2 expect roughly the same order
(the builds above used 2 parallel jobs). The 5 GB WSL memory suggestion in
`docs/ENVIRONMENT_SETUP.md` is a safety margin for the kernel link; peak
use observed here stayed well below it. All build scripts are incremental
and read their `make -j` value from `logs/jobs`.

## 11. Known limitations (by design)

* No physical layer: PCIe link training, TLPs, credits and ordering rules of
  the PCIe fabric are not modelled. QEMU delivers config/MMIO accesses as
  function calls.
* Single clock domain in the RTL; no CDC is claimed.
* QEMU DMA is cache-coherent; non-coherent effects are reproduced only via
  `swiotlb=force` bounce buffering.
* One outstanding memory request in the RTL; throughput figures will reflect
  simulation and IPC cost, not hardware capability.
* Interrupt and DMA latency figures come from the emulated system and
  include queueing; they are not hardware performance numbers.

---

## 12. Changes made during implementation

| Area | Original design | As built | Reason |
|---|---|---|---|
| PLL lock time / time model | fixed 16 cycles, free-running bridge clock | parameter (64 in co-simulation); PLL settling advances with bus activity | guest and RTL share no time base: a free-running simulator hid the sequencing bug (16 cycles) or showed it in only 3 of 5 runs (4096 cycles); activity-based progress makes it deterministic (6 of 6) |
| `PLL_LOCK` read | raw flop | qualified by `CLK_EN` | the raw flop reported "locked" for one cycle after the clock was disabled (found by `clock_reset_seq`) |
| Register snapshot | address order | `CLK_RST` read last | so `GATED_ACCESS` reports gated reads in the same snapshot |
| Driver recovery | stop + reset | stop, prove idle (all-ones is not idle), else fail with `-EIO` and leak buffers | a non-responding engine made the waiting process hang forever (fault lab 1a) |
| Fault lab 1 | one bug | 1a sequencing + 1b runtime PM | the two bugs masked each other |
| Scenario 3 amplifier | `DELAY_DONE` | `irq_thread_work_us` in both driver variants | `DELAY_DONE` shifts completions but does not widen the race window |
| TF-A | default build | `QEMU_USE_GIC_DRIVER=QEMU_GICV3` | the default GICv2 driver asserts on a GICv3 machine |
| Kernel config | required list | + `CONFIG_RD_GZIP`, `CONFIG_PM` | gzip initramfs; runtime PM |
| ITS glue symbol | `ARM_GIC_V3_ITS_PCI` | `ARM_GIC_ITS_PARENT` (6.18) | Kconfig changed upstream |
| Assertions | none planned | 5 protocol assertions (`-DVSOC_ASSERTIONS`) in unit tests and co-simulation | invariants checked every cycle; proven to fire by mutation testing |

