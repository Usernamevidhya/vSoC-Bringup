# vSoC-Bringup — Final Project Report

Author: Vidhyashree K Shetty · B.E. ECE, Bangalore Institute of Technology
Date: December 2026

## 1. Summary

A complete pre-silicon bring-up environment was built and verified:
custom Verilog RTL → Verilator → QEMU PCIe device → TF-A / U-Boot / ARM64
Linux → PCIe DMA driver → user-space tool, plus a fault lab and a 91-test
regression suite. Every result below comes from a build and a test run
whose logs are in `logs/`.

Reference build machine: Ubuntu 24.04.5, 2 vCPU, 7.8 GB RAM (cloud VM).
Toolchain: GCC 13.3, aarch64-linux-gnu-gcc 13.3, Verilator 5.020, Icarus 12.0,
Yosys 0.33, Python 3.13, pytest 9.1 (`logs/env_report_sandbox.txt`).

## 2. Acceptance criteria

| Criterion | Status | Evidence |
|---|---|---|
| Environment setup is reproducible | ✅ | `scripts/setup_environment.sh --check` → PASS; functional tool checks; pinned versions in `scripts/versions.env` |
| RTL compiles successfully | ✅ | Verilator `-Wall` clean (with and without assertions), Icarus, Yosys synthesis with no latches |
| Verilator testbench passes | ✅ | 22/22 (`logs/rtl_tests.log`) + Icarus 23/23 checks |
| CSR read/write works | ✅ | `csr_rw`, `reset_values`, `gated_access`, `ring_cfg_lock` |
| DMA descriptor processing works | ✅ | `dma_single`, `dma_multi_wrap`, `dma_64bit`, `dma_max_len`, error tests |
| CRC verified | ✅ | against zlib, known answer `crc32("12345678") = 0x9AE0DAAF`, in RTL, QEMU and guest |
| Interrupt generation verified | ✅ | `irq_mask_w1c`, `irq_set_wins`, MSI observed in guest RAM (qtest), MSI and INTx in Linux |
| Custom QEMU PCIe device integrated | ✅ | `vsoc-pci` in QEMU 11.1.4, 10/10 qtest tests |
| ARM64 Linux boots | ✅ | direct, U-Boot and TF-A + U-Boot (`logs/boot_*_boot_info.log`) |
| Linux enumerates the device | ✅ | `lspci -nn` → `01:00.0 [1234:5643]`, Express endpoint, 4 KiB BAR, MSI (`logs/boot_tfa_lspci.log`) |
| Driver builds and loads | ✅ | `W=1`, no warnings; insmod / rmmod / re-insmod in the guest |
| DMA transfers completed and verified | ✅ | 4 B to 64 KiB, batches of 32 and 63, three-way CRC check |
| MSI interrupts handled correctly | ✅ | MSI enabled, events via poll/read, 0 spurious, INTx fallback |
| User-space application works | ✅ | all `vsoc_test` commands exercised by `driver.sh` (28/28 checks) |
| Three fault scenarios reproducible | ✅ | `tests/faultlab` 9/9; scenario 1 split into 1a and 1b |
| Root causes and corrections documented | ✅ | `docs/fault-lab/scenario_{1,2,3}.md`, quotes checked against `logs/faultlab/evidence` |
| Automated regression suite runs | ✅ | `make test` → 91 passed; `make test-slow` → 92 incl. mutation check (`logs/test_report.md`) |
| README and architecture docs complete | ✅ | README, 6 docs, 3 fault-lab reports |
| GitHub repository clean and reproducible | ✅ | fresh clone: `make all` + `make test` 91/91 (§6) |

## 3. Implemented features

**RTL (`rtl/vsoc_dma_accel.v`, 663 lines, 678 flip-flops).** CSR bank
(15 registers) with always-on and engine domains; clock enable with a
modelled PLL settle time; soft-reset sequencer; descriptor-ring DMA
engine with 64-bit addressing; one-word-per-cycle CRC-32; W1C interrupts
(event wins) with MSI re-arm; watchdog with drain of in-flight
responses; error detection (ownership, alignment, length, bus error,
watchdog, ring configuration); five fault injectors; five simulation
assertions.

**QEMU device and bridge.** PCIe endpoint with BAR0, 64-bit MSI and
INTx; DMA through the bus-master address space; reset forwarding;
all-ones on simulator loss; trace events and statistics; deadlock-free
two-channel socket protocol; cycle-stamped transaction log and VCD.

**Boot chain.** TF-A v2.16.0 (GICv3), U-Boot v2026.10, Linux 6.18.67
(47-option fragment), static BusyBox and pciutils, autorun test hook.

**Driver.** Probe with read-back validation; 64/32-bit DMA mask;
coherent ring; streaming payloads; `dma_wmb`/`dma_rmb` ordering; MSI/INTx
threaded handler (ack-first, drain); timeout recovery that never frees
memory a busy engine may write; runtime PM clock gating; `/dev/vsoc0`
with seven ioctls, read/poll events and a read-only mmap of the ring;
debugfs; six tracepoints; fault-lab switches.

**Tools and tests.** `vsoc_test` (eight commands); pytest suite (91
tests) with JUnit/Markdown/HTML report; mutation testing (9/9); GDB
exception-level check; VCD-to-PNG renderer.

## 4. Successful integration milestones

| # | Milestone | Commit |
|---|---|---|
| 1 | Environment + architecture audit | `M1` |
| 2 | RTL + Verilator/Icarus verification | `M2` |
| 3 | QEMU device + Verilator bridge | `M3` |
| 4 | ARM64 boot chain | `M4` |
| 5–7 | Driver, DMA/IRQ, user space | `M5-7` |
| 8 | Fault lab | `M8` |
| 9 | Regression framework | `M9` |
| 10 | Documentation and release | `M10` |

## 5. Problems found during the project (selection)

Each was found by a test or tool, not by inspection after the fact:

1. RTL: `PLL_LOCK` read one cycle stale after the clock was disabled (`clock_reset_seq`).
2. Tests: the watchdog test could not detect a missing drain state (mutation testing).
3. Boot: `RD_GZIP` missing; `/bin/sh` missing for `/init`; TF-A GICv2/GICv3 mismatch (QEMU monitor + debug build).
4. pciutils 3.15.0 `lspci` prints the interrupt pin off by one (upstream, unfixed on master).
5. Driver: a register snapshot read `CLK_RST` before the gated accesses it should report.
6. Driver: an all-ones STATUS satisfied an "is idle" poll.
7. Driver: a waiting process hung forever when recovery could not prove the engine idle.
8. Co-simulation time model: a free-running RTL clock hid the driver's clock-sequencing bug, then made it flaky (3/5); PLL settling now advances with bus activity (6/6).
9. Test harness: on a fresh clone, driver tests read a log committed in the repo and reported stale passes; logs are now deleted before each run.
10. Build: first-time BusyBox configuration died of SIGPIPE under `pipefail` (only on a clean checkout).

## 6. Reproduction

```bash
git clone <repo> ~/vSoC-Bringup && cd ~/vSoC-Bringup
make setup      # Ubuntu 24.04 / WSL2
make all
make test       # -> logs/test_report.md
make test-slow  # adds the mutation check
```

Final verification: a fresh `git clone` into an empty directory, all
upstream sources fetched from scratch, then `make setup`, `make all`,
`make test` (`logs/fresh_clone_verification.log`):

| Step | Result | Wall time (2 vCPU) |
|---|---|---|
| `make setup` | PASS | seconds |
| `make all` (fetch + QEMU + boot chain + driver + RTL) | rc 0 | 11 min 47 s |
| `make test` | **91 passed, 0 failed** | 1 min 18 s |

The first two fresh-clone runs failed, and each failure was fixed at its
cause: a BusyBox configure step killed by SIGPIPE (only on a clean
checkout), a test harness that read a stale committed log and reported
false passes, and a fault-lab scenario that reproduced only 3 times in 5
because of the co-simulation time model (§5).

## 7. Known limitations and remaining work

Limitations are listed in the README (no physical layer, coherent DMA
in QEMU, IPC-bound throughput, activity-based RTL time, single clock
domain, documented race amplifier in scenario 3).

Remaining work, not started: burst/shared-memory transport, IOMMU, MSI-X
with multiple queues, FPGA prototype, and SystemVerilog/UVM coverage.

The full build and `make test` were repeated from the released source on
the author's laptop (WSL2, Ubuntu 24.04, Intel i3, 4 cores): `make all`
succeeded and `make test` reported 91 passed, 0 failed.

## 8. Technical skills demonstrated

RTL design and verification (FSMs, handshakes, CRC, interrupts, clock and
reset domains, assertions, mutation testing, synthesis checks); QEMU
device modelling and co-simulation; PCIe enumeration and MSI; ARM64
exception levels and the TF-A/U-Boot boot flow; Linux PCI driver
development (DMA API, memory ordering, threaded IRQs, runtime PM,
character devices, debugfs, tracepoints); systematic debugging with
waveforms, transaction logs, ftrace, DMA-API debug, the QEMU monitor and
GDB; test automation with pytest.

## 9. Resume-ready description

**vSoC-Bringup — pre-silicon SoC bring-up and Linux PCIe DMA stack**
(Verilog, Verilator, QEMU, C, ARM64 Linux, Python)
* Designed a DMA + CRC-32 accelerator in Verilog (descriptor-ring engine,
  W1C/MSI interrupt logic, clock/reset domains, fault injection); verified
  with 22 Verilator tests, an Icarus testbench, assertions and mutation
  testing (9/9 injected bugs detected); Yosys-synthesizable.
* Integrated the RTL into QEMU as a virtual PCIe endpoint through a custom
  socket co-simulation bridge; booted ARM64 Linux 6.18 via TF-A and U-Boot
  and verified the EL3→EL2→EL1 hand-off with GDB.
* Wrote the Linux PCIe driver: coherent descriptor ring, streaming DMA,
  MSI with threaded handler, runtime PM, timeout recovery, char device
  and debugfs.
* Reproduced and fixed three bring-up bugs (clock sequencing, DMA
  ownership, interrupt-acknowledge race) with waveform, transaction-log
  and ftrace evidence; 91-test pytest regression suite.

*Wording note:* describe it as a pre-silicon / software-emulated
environment. It did not involve physical silicon or a physical PCIe link.
