# vSoC-Bringup

Pre-silicon SoC bring-up simulation: a custom Verilog DMA/CRC accelerator,
simulated with Verilator, exposed to an ARM64 Linux guest as a virtual PCIe
device in QEMU, booted through TF-A and U-Boot, and driven by an out-of-tree
Linux PCIe/DMA driver.

> This is a **software-emulated** integration environment. There is no
> physical PCIe link and no silicon; see [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) §11.

## Status

| Milestone | State |
|---|---|
| 1. Environment + architecture | done — `scripts/setup_environment.sh` passes, [ARCHITECTURE.md](docs/ARCHITECTURE.md) |
| 2. RTL + Verilator verification | not started |
| 3. QEMU device + bridge | not started |
| 4. ARM64 boot chain | not started |
| 5–7. Driver, DMA/IRQ, user space | not started |
| 8. Fault lab | not started |
| 9. Regression suite | not started |
| 10. Release docs | not started |

Only completed milestones are claimed; this table is updated with real test
results as each one lands.

## Quick start

```bash
./scripts/setup_environment.sh --check
```

See [docs/ENVIRONMENT_SETUP.md](docs/ENVIRONMENT_SETUP.md).
