# vSoC-Bringup

**Pre-silicon SoC bring-up: a Verilog DMA/CRC accelerator, simulated with
Verilator, attached to an ARM64 Linux guest as a QEMU PCIe device, booted
through TF-A and U-Boot, and driven by an out-of-tree Linux PCIe/DMA
driver, with a fault lab that reproduces three classic bring-up bugs.**

> This is a *software-emulated* integration environment. There is no
> physical PCIe link and no silicon: QEMU models PCIe transactions as
> function calls, and timing figures describe the emulated system.
> See [Known limitations](#known-limitations).

## Why

Before a chip exists, firmware and driver teams already need to bring it
up: find out how the reset and clock sequence really works, whether the
DMA ownership protocol holds, whether interrupts can be lost. This project
rebuilds that workflow end to end at laptop scale. The hardware under test
is real RTL, the software stack is the real ARM64 boot chain and a real
Linux driver, and the bugs are reproduced and fixed with evidence from
every layer.

## Architecture

```mermaid
flowchart TB
    subgraph GUEST["QEMU guest: ARM64 virt, 2 x Cortex-A57, GICv3 + ITS"]
        TFA["TF-A v2.16 · EL3<br/>BL1 → BL2 → BL31 (PSCI)"] --> UB["U-Boot v2026.10 · EL2"]
        UB --> LNX["Linux 6.18.67 · entered at EL2, runs at EL1"]
        LNX --> DRV["vsoc_pcie.ko<br/>ring · MSI · runtime PM · /dev/vsoc0"]
        APP["vsoc_test"] -->|ioctl · read/poll · mmap| DRV
    end
    subgraph QEMU["QEMU 11.1.4 process"]
        DEV["vsoc-pci<br/>PCIe endpoint, BAR0, MSI"]
        RAM[("guest RAM")]
    end
    subgraph SIM["Verilator process"]
        BR["vsoc_bridge"] --> RTL["vsoc_dma_accel.v"]
    end
    DRV -- "readl / writel" --> DEV
    DEV <-- "MMIO channel" --> BR
    BR -- "event channel: DMA, IRQ" --> DEV
    DEV -- "pci_dma_read/write" --> RAM
    DEV -- "msi_notify → ITS → LPI" --> LNX
```

### Hardware/software data flow of one transfer

```mermaid
sequenceDiagram
    participant A as vsoc_test
    participant D as driver
    participant H as RTL (via QEMU + bridge)
    A->>D: ioctl(XFER, src, dst, len)
    D->>D: dma_map_single(src, TO_DEVICE), (dst, FROM_DEVICE)
    D->>D: fill descriptor, dma_wmb(), set OWN
    D->>H: writel(TAIL_PTR)  doorbell
    H->>H: fetch descriptor, copy word by word, CRC-32
    H->>H: write CRC, then flags (DONE) last
    H-->>D: MSI
    D->>D: hardirq: read + ack IRQ_STATUS; thread: drain DONE descriptors (dma_rmb)
    D->>D: dma_unmap_single (device → CPU hand-off)
    D-->>A: data, hardware CRC, CPU-side CRC, latency
```

## Technology stack

| Layer | What | Where |
|---|---|---|
| RTL | Verilog-2005 DMA + CRC-32 engine, 15 registers, 5 fault injectors | `rtl/` |
| Verification | Verilator 5.020, Icarus 12, Yosys 0.33, assertions, mutation testing | `sim/`, `tests/rtl/` |
| Device model | QEMU 11.1.4 PCIe endpoint + socket bridge to the RTL | `qemu/`, `sim/vsoc_bridge.cpp` |
| Firmware | TF-A v2.16.0, U-Boot v2026.10 | `boot/`, `scripts/build_boot_chain.sh` |
| OS | Linux 6.18.67 LTS (arm64), BusyBox initramfs | `boot/configs/` |
| Driver | out-of-tree PCI driver | `driver/` |
| Tool | `vsoc_test` CLI | `userspace/` |
| Tests | pytest, qtest, GDB, ftrace, DMA-API debug | `tests/` |

## Register map (BAR0, 32-bit)

| Off | Register | Domain | Notes |
|---|---|---|---|
| 0x00 | `ID_VER` | always-on | `0x56430100` |
| 0x04 | `CLK_RST` | always-on | CLK_EN, SOFT_RST (self-clearing), PLL_LOCK, RST_DONE, GATED_ACCESS (sticky W1C) |
| 0x08 | `CTRL` | engine | RUN, WDOG_EN, WDOG_TIMEOUT |
| 0x0C | `STATUS` | engine | IDLE, BUSY, HALTED, RUN, FSM state, last error |
| 0x10 | `IRQ_STATUS` | always-on | DONE, ERR, WDOG (W1C; a same-cycle event beats the clear) |
| 0x14 | `IRQ_MASK` | always-on | 1 = masked; all masked out of reset |
| 0x18/0x1C | `RING_BASE_LO/HI` | engine | 64-bit, 32-byte aligned, writable only while stopped |
| 0x20 | `RING_LEN` | engine | power of two, 2..1024 |
| 0x24 / 0x28 | `TAIL_PTR` / `HEAD_PTR` | engine | doorbell / hardware progress |
| 0x2C | `CRC_RESULT` | engine | CRC of the last descriptor |
| 0x30 | `FAULT_INJ` | always-on | clock gate, delayed completion, CRC corrupt, drop MSI, bus stall |
| 0x34 / 0x38 | `SCRATCH` / `DONE_COUNT` | AON / engine | additions for testing |

Engine registers read `0xFFFFFFFF` while the engine clock is off or the
engine has not been reset. Full map: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) §3.

## DMA architecture

A ring of 32-byte descriptors (64-bit source and destination, length,
flags, CRC). Software owns a descriptor until it sets `OWN`; the hardware
hands it back by writing the CRC first and the flags word (DONE, error
code) **last**, so a DONE seen by the CPU means the data and CRC are
already in memory. The ring lives in coherent memory; payloads use
streaming mappings with explicit direction. Details:
[ARCHITECTURE.md](docs/ARCHITECTURE.md) §4, [LINUX_DRIVER.md](docs/LINUX_DRIVER.md) §2–3.

## Boot sequence

TF-A BL1 (EL3) → BL2 → BL31 (EL3, stays resident for PSCI) → U-Boot (EL2)
→ Linux entered at EL2, running at EL1. Verified by the kernel log, by
the driver reading `CurrentEL`, and with GDB reading PSTATE at the reset
vector, the BL33 entry point and `start_kernel`:
[docs/BOOT_FLOW.md](docs/BOOT_FLOW.md).

## Interrupt architecture

One MSI vector through the GICv3 ITS (INTx fallback). The device sends an
MSI when an unmasked status bit becomes pending, and again when software
acknowledges or unmasks while something is still pending. The driver's
hardirq reads `IRQ_STATUS`, acknowledges exactly those bits, and wakes a
thread that reclaims every DONE descriptor until none are left.

## Build

On Ubuntu 24.04 (native or WSL2; see [docs/ENVIRONMENT_SETUP.md](docs/ENVIRONMENT_SETUP.md)):

```bash
git clone https://github.com/Usernamevidhya/vSoC-Bringup.git ~/vSoC-Bringup && cd ~/vSoC-Bringup   # not under /mnt/c on WSL
make setup        # checks the toolchain, installs missing packages after asking
make all          # fetches pinned sources, builds QEMU, boot chain, driver, tool, RTL sim
```

## Run

```bash
make run                                   # interactive: TF-A -> U-Boot -> Linux shell
# in the guest:
insmod /opt/vsoc/modules/vsoc_pcie.ko
vsoc_test info
vsoc_test dma -n 8
vsoc_test irq -n 8
vsoc_test registers
cat /sys/kernel/debug/vsoc0/stats
poweroff -f

scripts/run_qemu.sh --mode direct|uboot|tfa --run driver   # automated guest test
scripts/run_qemu.sh --mode tfa --bridge-log rtl.log --vcd rtl.vcd   # with RTL trace + waveform
```

## Test results

`make test` has passed on two machines: a cloud VM (Ubuntu 24.04, 2 vCPU)
and the author's laptop (WSL2, Ubuntu 24.04, Intel i3, 4 cores: 91 passed
in 67 s). The committed logs and `logs/test_report.md` are from the laptop run.

| Suite | Tests | Result |
|---|---|---|
| RTL: lint, Icarus TB, Yosys synthesis, 22 Verilator tests, header sync | 28 | pass |
| QEMU device + bridge (qtest, no guest OS) | 10 | pass |
| Boot chain: 3 boot modes, TF-A stage order, lspci, GDB exception levels | 6 | pass |
| Linux driver + tool in the guest (MSI and INTx) | 37 | pass |
| Fault lab: faulty vs. correct driver, report-evidence check | 10 | pass |
| **Total** | **91** | **91 passed** |

Also run separately (`make test-slow`): RTL mutation check, **9/9 injected
bugs detected**.

## Debugging examples: the fault lab

| Scenario | Bug | What gave it away | Report |
|---|---|---|---|
| 1a | reset requested before the PLL locked | RTL log: `CLK_EN` at cycle 11, `SOFT_RST` at 12, lock needs 64; `RST_DONE=0`, engine reads all-ones (6 of 6 runs) | [scenario_1.md](docs/fault-lab/scenario_1.md) |
| 1b | register dump without a runtime-PM reference | ftrace: autosuspend, no resume before the read | [scenario_1.md](docs/fault-lab/scenario_1.md) |
| 2 | DMA sync with the wrong direction | correct data but DMA-API warning; with `swiotlb=force` the CPU reads the `0xA5` poison | [scenario_2.md](docs/fault-lab/scenario_2.md) |
| 3 | interrupt acknowledged after processing | waveform: a coalesced completion erased by an ack-all write; 21/32 bursts lost vs. 0/32 fixed | [scenario_3.md](docs/fault-lab/scenario_3.md) |

### Waveforms

Rendered from the real VCD files by `scripts/vcd_plot.py` (GTKWave needs
a display; the same `.vcd` files open in it directly).

Scenario 3, faulty driver: descriptor N+1 completes while the status bit
is still pending (no new MSI), then the ack-all write erases it.
![scenario 3 faulty](docs/img/s3_bug.png)

Scenario 3, fixed driver: ack first, so the next completion raises a fresh MSI.
![scenario 3 fixed](docs/img/s3_fix.png)

Scenario 1a: the reset request arrives before `pll_lock`; `rst_done` never rises.
![scenario 1a](docs/img/s1a_bug.png)

RTL unit test: CRC write-back, then the flags word, then HEAD, then the interrupt.
![dma end](docs/img/rtl_dma_end.png)

## Known limitations

* No physical layer: PCIe link training, TLPs, credits, ordering rules and
  completion timeouts are not modelled.
* QEMU DMA is cache-coherent. Non-coherent effects are reproduced only
  through `swiotlb=force` bounce buffering.
* The bridge costs two socket round trips per 32-bit DMA word: a 64 KiB
  copy takes about 0.9 s of wall time. Latency numbers in debugfs describe
  this emulated path (and include queueing), not hardware.
* RTL cycle counts measure RTL activity; the clock does not advance while
  the RTL waits for QEMU.
* Single clock domain, one outstanding memory transaction, no IOMMU.
* Fault-lab scenario 3 uses a documented race-window amplifier
  (`irq_thread_work_us`), applied equally to the faulty and correct driver.
* Built and tested on Ubuntu 24.04 only: a cloud VM (2 vCPU) and WSL2 on
  the author's laptop (Intel i3). The mutation check (`make test-slow`) was
  run on the cloud VM. Other distributions and ARM64 hosts are untested.

## Future improvements

* Burst DMA and a shared-memory transport (memfd + eventfd) for the bridge.
* An IOMMU (`-device virtio-iommu`/SMMUv3) so DMA addresses really differ
  from physical addresses.
* Multiple MSI vectors / MSI-X, per-queue rings.
* FPGA prototype of the same RTL with the same driver.
* SystemVerilog assertions and functional coverage (cocotb or UVM).

## Documentation

| Document | Content |
|---|---|
| [ARCHITECTURE.md](docs/ARCHITECTURE.md) | design, register map, protocols, corrections to the original spec, as-built changes |
| [ENVIRONMENT_SETUP.md](docs/ENVIRONMENT_SETUP.md) | WSL2 / Ubuntu setup |
| [QEMU_INTEGRATION.md](docs/QEMU_INTEGRATION.md) | device model, bridge protocol, PCI configuration |
| [BOOT_FLOW.md](docs/BOOT_FLOW.md) | TF-A, U-Boot, Linux, exception levels, bring-up issues |
| [LINUX_DRIVER.md](docs/LINUX_DRIVER.md) | driver design, DMA, interrupts, recovery, runtime PM |
| [fault-lab/](docs/fault-lab/) | three scenarios with logs, waveforms, root cause, fix, regression test |
| [LEARNING_GUIDE.md](docs/LEARNING_GUIDE.md) | concepts and module-by-module explanations |
| [INTERVIEW_PREPARATION.md](docs/INTERVIEW_PREPARATION.md) | questions, answers, debugging stories |
| [FINAL_PROJECT_REPORT.md](FINAL_PROJECT_REPORT.md) | what was built and verified |

## License

MIT (see `LICENSE`). The Linux driver is GPL-2.0, as required for a
kernel module using GPL-only symbols.
