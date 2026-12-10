# Environment Setup

## Supported host

| | Tested | Expected to work |
|---|---|---|
| OS | Ubuntu 24.04.5 LTS (cloud build machine, 2 cores, 7.8 GB RAM) | Ubuntu 24.04 under WSL2 on Windows 10/11 |
| Disk | 3.4 GB used for sources + builds | ≥ 8 GB free on the **Linux** filesystem (margin included) |
| RAM | — | ≥ 5 GB visible to Linux for the kernel build |

The reference build for this repository was done on the cloud machine above;
its verified tool versions are in `logs/env_report_sandbox.txt`.

## 1. WSL2 preparation (Windows side — do this yourself)

```powershell
wsl -l -v                       # must show Ubuntu-24.04, VERSION 2
```

WSL2 gives Linux about half of the PC's RAM by default. On an 8 GB laptop that
is ~4 GB, which can run out while linking the Linux kernel. If
`setup_environment.sh` warns about memory, create
`C:\Users\<you>\.wslconfig`:

```ini
[wsl2]
memory=5GB
swap=8GB
```

then run `wsl --shutdown` in PowerShell and reopen Ubuntu. The script never
writes this file for you, because it changes Windows-side behaviour for every
WSL distro.

## 2. Clone onto the Linux filesystem

```bash
cd ~                       # NOT /mnt/c/...
git clone <your-repo-url> vSoC-Bringup
cd vSoC-Bringup
```

Why: `/mnt/c` is the Windows drive seen through a translation layer; builds
there are several times slower, and the Linux kernel source contains file
names that differ only in letter case, which NTFS cannot store.

Open it in VS Code with the **WSL** extension: `code .` from the Ubuntu shell.

## 3. Run the setup script

```bash
./scripts/setup_environment.sh --check   # report only, changes nothing
./scripts/setup_environment.sh           # installs missing apt packages (asks first)
```

What it does:

1. Detects Ubuntu version and WSL, warns if the repo sits under `/mnt/`.
2. Measures cores / RAM / swap / disk and writes a safe `make -j` value to
   `logs/jobs` (min of cores and ~RAM/1.5 GB), used by every build script.
3. Lists missing apt packages and installs them only after you confirm.
4. **Functionally** verifies tools: compiles and runs a Verilog module with
   Verilator and with Icarus, cross-compiles a static ARM64 program, imports
   pytest. A tool that is merely on `PATH` but broken is reported as FAIL.
5. Writes `logs/env_report.txt` and exits non-zero on any failure.

## 4. Package list and why each is needed

| Package(s) | Used in |
|---|---|
| `build-essential`, `git` | everything |
| `verilator` (5.020) | M2 RTL simulation, M3 bridge |
| `iverilog` (12.0) | M2 pure-Verilog testbench (second, independent simulator) |
| `gtkwave` | viewing `waveforms/*.vcd` (needs WSLg on Windows 11) |
| `gcc-aarch64-linux-gnu`, `g++-aarch64-linux-gnu` | kernel, driver, BusyBox, user-space tool |
| `bison flex bc libssl-dev libncurses-dev` | Linux kernel and U-Boot build |
| `device-tree-compiler`, `u-boot-tools` | inspecting the DTB, `mkimage` |
| `ninja-build pkg-config libglib2.0-dev libpixman-1-dev libslirp-dev python3-venv` | building QEMU from source |
| `cpio`, `file` | packing the initramfs, checking ELF types |
| `libfdt-dev` | QEMU device-tree support |
| `zlib1g-dev` | reference CRC-32 in the Verilator testbench |
| `yosys` | synthesis check of the RTL (no latches) |
| `gdb-multiarch` | exception-level check through QEMU's gdbstub |
| `python3-pytest`, `python3-matplotlib` | regression suite; timing diagrams from VCDs |

QEMU is **not** installed from apt: a custom device has to be compiled into
QEMU's source tree. `scripts/build_qemu.sh` (Milestone 3) builds a pinned
release into `qemu/build/` without touching the system QEMU.

## 5. GTKWave on WSL

Windows 11 includes WSLg, so `gtkwave waveforms/<file>.vcd` opens a window
directly. On Windows 10 either install an X server (e.g. VcXsrv) or copy the
`.vcd` to Windows and open it with the Windows build of GTKWave.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `make` killed during kernel link, `dmesg` shows OOM | raise `memory=` / `swap=` in `.wslconfig`, or lower `logs/jobs` to 1 |
| very slow builds, odd git status in `linux/` | repo is under `/mnt/c`; move it to `~` |
| `gtkwave: Could not initialize GTK` | no display; see §5 |

## 6. Building and testing after setup

```bash
make all          # QEMU, boot chain, driver, tool, RTL simulators (incremental)
make test         # 91 tests, report in logs/test_report.md
make run          # interactive boot: TF-A -> U-Boot -> Linux, then try:
                  #   insmod /opt/vsoc/modules/vsoc_pcie.ko
                  #   vsoc_test info ; vsoc_test dma -n 8 ; vsoc_test registers
                  #   poweroff -f
```
Measured build times are in [ARCHITECTURE.md](ARCHITECTURE.md) §10.
