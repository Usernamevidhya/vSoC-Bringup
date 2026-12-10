# QEMU Integration — `vsoc-pci` and the Verilator bridge

QEMU 11.1.4, `aarch64-softmmu`, built from source by `scripts/build_qemu.sh`.
The device source lives in this repository (`qemu/hw/misc/vsoc_pci.c`) and
is symlinked into the QEMU tree together with one Kconfig entry, one meson
line and seven trace events.

> This is a virtual PCIe endpoint. QEMU delivers configuration and memory
> transactions as function calls: there is no link layer, no TLPs, no flow
> control and no link training. The PCIe capability exists so that the
> guest sees an Express endpoint and runs the normal Linux code paths.

## 1. Command line

```bash
sim/build/vsoc_bridge --socket /tmp/vsoc.sock [--log rtl.log] [--vcd rtl.vcd] &
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a57 ... \
    -device pcie-root-port,id=rp0,chassis=1,addr=1.0 \
    -device vsoc-pci,id=vsoc0,bus=rp0,socket=/tmp/vsoc.sock
```

`scripts/run_qemu.sh` does both. Device properties:

| Property | Default | Meaning |
|---|---|---|
| `socket` | (required) | UNIX socket of the bridge |
| `connect-timeout` | 10000 ms | how long realize() retries the connection |
| `stat-*` | read-only | counters via QMP `qom-get` (MMIO reads/writes, DMA reads/writes/errors, MSI sent/suppressed) |

## 2. PCI configuration (as the guest sees it)

From `logs/boot_tfa_lspci.log` (pciutils 3.15.0, static, in the guest):

```
00:00.0 Class [0600]: Device [1b36:0008]           QEMU PCIe host bridge
00:01.0 Class [0604]: Device [1b36:000c]           pcie-root-port
01:00.0 Class [0880]: Device [1234:5643] (rev 01)  vsoc-pci
	Region 0: Memory at 10000000 (32-bit, non-prefetchable) [size=4K]
	Capabilities: [40] MSI: Enable+ Count=1/1 Maskable- 64bit+
	Capabilities: [80] Express (v2) Endpoint, IntMsgNum 0
		LnkCap:	Port #0, Speed 2.5GT/s, Width x1
```

| Field | Value | Why |
|---|---|---|
| Vendor / device | `0x1234` / `0x5643` | 0x1234 is the ID QEMU's own experimental devices use; no real vendor's ID is borrowed |
| Class | `0x0880` | "system peripheral, other" |
| Revision | `0x01` | |
| BAR0 | 4 KiB, 32-bit, non-prefetchable | registers have side effects (W1C, doorbell), so never prefetchable |
| Interrupt pin | INTA (`0x01`) | INTx fallback |
| MSI | 1 vector, 64-bit address, no per-vector mask | |
| PCIe capability | Express v2 endpoint at 0x80 | link speed/width are QEMU's defaults, not a modelled link |

**A pciutils bug found here:** `lspci -vvv` prints `Interrupts: pin B` for
this device. The raw register says pin A (`setpci INTERRUPT_PIN.b` → `01`).
In pciutils 3.15.0 (and on its master branch, as of 2026-11-10),
`lspci.c:show_irqs()` prints `'A' + int_pin` instead of `'A' + int_pin - 1`.
The tests check the raw register.

## 3. The bridge protocol

`include/vsoc_bridge_proto.h`: fixed 32-byte messages over one UNIX socket
path, two connections.

```mermaid
sequenceDiagram
    participant V as Guest vCPU (holds BQL)
    participant D as vsoc-pci (QEMU)
    participant M as QEMU main loop
    participant B as vsoc_bridge
    participant R as RTL (Verilated)
    V->>D: writel(TAIL_PTR)
    D->>B: MMIO_WRITE (mmio channel)
    B->>R: CSR write, 1 cycle
    B-->>D: REPLY
    D-->>V: return (doorbell is posted)
    R->>B: memory request (descriptor fetch)
    B->>M: DMA_READ (event channel)
    M->>M: pci_dma_read() on guest RAM
    M-->>B: REPLY data
    B->>R: memory response
    Note over R: copy, CRC, write-backs ...
    R->>B: msi_req pulse
    B->>M: IRQ_MSI
    M->>V: msi_notify() -> GIC ITS -> LPI
```

| Channel | Direction | Messages | Who services it in QEMU |
|---|---|---|---|
| MMIO | QEMU → bridge, synchronous | `MMIO_READ`, `MMIO_WRITE`, `RESET` | the vCPU thread doing the access |
| event | bridge → QEMU, asynchronous | `DMA_READ`, `DMA_WRITE`, `IRQ_MSI`, `IRQ_LEVEL` | an fd handler in the main loop |

### Why two processes and sockets
Linking the Verilated C++ model into QEMU's C/meson build would be faster,
but it would tie QEMU's build to Verilator's runtime and make the RTL
clock part of QEMU's event loop. A separate process keeps both builds
independent and lets the RTL run its own clock loop. The same split is
used by research co-simulation frameworks such as SimBricks. Shared memory
plus eventfd would remove most of the IPC cost but needs a lock-free ring
protocol on both sides; sockets were chosen for debuggability, and the
throughput cost is listed under limitations.

### The deadlock rule
A vCPU thread doing MMIO holds QEMU's Big QEMU Lock (BQL) while it waits
for the bridge's reply. DMA requests are serviced by the main loop, which
needs the BQL. So the bridge must **keep answering MMIO while one of its
DMA requests is outstanding**. The RTL makes this possible: its CSR port
and memory port are independent, so a CSR access can be clocked while the
engine waits for memory. A doorbell write returns as soon as `TAIL_PTR` is
latched; it never waits for the DMA it triggers.

### Bus mastering, reset, link loss
* DMA uses `pci_dma_read()` / `pci_dma_write()`, which go through the
  device's bus-master address space. With Bus Master Enable clear they
  fail, and the RTL records error 4 (bus error): see
  `test_bus_master_disabled`.
* Machine reset, secondary-bus reset and FLR call the device's reset hold
  phase, which sends `RESET`; the bridge pulses the RTL's `rst_n`.
* If the bridge dies, reads return `0xFFFFFFFF`, which is what a PCIe read
  to a vanished endpoint returns, and QEMU keeps running.

## 4. Time model

The RTL clock advances only while the design has work (`busy` output) and
is not waiting for QEMU, or when an MMIO access arrives. An idle device
costs no CPU, and cycle counts in logs measure **RTL activity, not wall
time**.

The guest and the RTL share no time base, and that matters for timing
bugs (fault-lab scenario 1). With a free-running bridge clock and a
16-cycle PLL, a driver that skipped the `PLL_LOCK` wait still worked: the
simulator finished the lock between two guest writes. A 4096-cycle PLL
made the bug appear in only 3 of 5 runs, depending on host load. The
final model removes PLL settling from the RTL's simulation-only `busy`
hint. The PLL counter therefore advances with bus activity, and the
bridge build uses `-GPLL_LOCK_CYCLES=64`: a driver that polls sees the
lock after about 64 accesses, while one that does not is too early on
every run. Unit tests keep 16 cycles and clock the design explicitly.

## 5. Observability

| What | How |
|---|---|
| RTL transaction log | `vsoc_bridge --log FILE`: every MMIO, DMA, MSI and INTx change, stamped with the RTL cycle |
| RTL waveform | `vsoc_bridge --vcd FILE --vcd-cycles N` |
| QEMU trace | `-trace 'vsoc_*'` (`run_qemu.sh --trace 'vsoc_*'`) |
| Device counters | QMP `qom-get /machine/peripheral/vsoc0 stat-dma-reads` … |
| Assertions | the bridge is built with `-DVSOC_ASSERTIONS`; a protocol violation stops it |

## 6. Tests (`tests/qemu`, 10 cases, no guest OS)

QEMU runs with the qtest accelerator; the test acts as firmware. It
configures the root port and BAR through ECAM, then drives DMA into guest
RAM: enumeration and BAR sizing, MMIO reaching the RTL, DMA in guest RAM
(520 transactions counted on both sides), DMA above 4 GiB crossing a
4 GiB boundary, MSI written into RAM and observed, MSI disabled, Bus
Master disabled, reset propagation, and simulator loss.
