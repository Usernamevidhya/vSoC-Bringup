#!/usr/bin/env bash
# =============================================================================
# vSoC-Bringup : development environment setup
#
# Target: Ubuntu 24.04 (native or WSL2). Idempotent: safe to re-run.
#
#   ./scripts/setup_environment.sh            check, then install what's missing (asks first)
#   ./scripts/setup_environment.sh --check    only report; change nothing
#   ./scripts/setup_environment.sh --yes      install without the confirmation prompt
#
# What it changes on your system (only with your confirmation):
#   * apt packages listed in PKGS below (needs sudo)
# What it never changes:
#   * your shell rc files, git config, Python site-packages, or anything on the
#     Windows side (.wslconfig is only *suggested*, never written)
#
# Output: logs/env_report.txt
# =============================================================================
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPORT="$REPO_ROOT/logs/env_report.txt"
mkdir -p "$REPO_ROOT/logs"

MODE=install
case "${1:-}" in
  --check) MODE=check ;;
  --yes)   MODE=yes ;;
  "")      ;;
  *) echo "usage: $0 [--check|--yes]"; exit 2 ;;
esac

# Package -> why we need it. Kept explicit so the script documents itself.
PKGS=(
  build-essential          # gcc/g++/make for the Verilator model and host tools
  git                      # version control, fetching QEMU/kernel/U-Boot/TF-A
  python3 python3-pytest   # regression framework (Milestone 9)
  verilator                # cycle-based RTL simulation (Milestone 2)
  iverilog                 # event-driven sim for the pure-Verilog testbench
  gtkwave                  # VCD waveform viewer (needs WSLg / an X display)
  gcc-aarch64-linux-gnu g++-aarch64-linux-gnu   # ARM64 cross toolchain
  device-tree-compiler     # dtc: inspect QEMU's generated device tree
  bison flex bc libssl-dev libncurses-dev       # Linux kernel / U-Boot build deps
  u-boot-tools             # mkimage
  ninja-build pkg-config libglib2.0-dev libpixman-1-dev libslirp-dev  # QEMU build deps
  python3-venv             # QEMU's configure creates a venv
  libfdt-dev               # QEMU device-tree support (system libfdt)
  cpio file                # packing the initramfs, checking ELF types
  zlib1g-dev               # reference CRC-32 in the Verilator testbench
  yosys                    # synthesis check of the RTL (no latches)
  gdb-multiarch            # exception-level check through QEMU's gdbstub
  python3-matplotlib       # timing diagrams rendered from VCD files
)
# strip comments
PKG_LIST=()
for p in "${PKGS[@]}"; do PKG_LIST+=("$p"); done

ok()   { printf '  [ OK ] %s\n' "$*"; }
warn() { printf '  [WARN] %s\n' "$*"; }
bad()  { printf '  [FAIL] %s\n' "$*"; }

# ---------------------------------------------------------------------------
echo "== 1. Platform"
. /etc/os-release
echo "  ${PRETTY_NAME}, kernel $(uname -r)"
[[ "${VERSION_ID}" == "24.04" ]] || warn "tested on Ubuntu 24.04; you have ${VERSION_ID}"

IS_WSL=0
grep -qi microsoft /proc/version 2>/dev/null && IS_WSL=1
if (( IS_WSL )); then
  ok "running under WSL2"
  case "$REPO_ROOT" in
    /mnt/*) bad "repo is on the Windows filesystem ($REPO_ROOT)."
            echo "         Builds will be very slow and the Linux kernel tree will not"
            echo "         check out correctly (case-sensitive file names). Clone it under ~ instead."
            ;;
    *)      ok "repo is on the Linux filesystem" ;;
  esac
fi

# ---------------------------------------------------------------------------
echo "== 2. Resources"
CORES=$(nproc)
MEM_KB=$(awk '/MemTotal/ {print $2}' /proc/meminfo)
SWAP_KB=$(awk '/SwapTotal/ {print $2}' /proc/meminfo)
DISK_GB=$(df -BG --output=avail "$REPO_ROOT" | tail -1 | tr -dc 0-9)
MEM_GB=$(( MEM_KB / 1024 / 1024 ))
echo "  cores=$CORES  ram=${MEM_GB}GB  swap=$((SWAP_KB/1024/1024))GB  free_disk=${DISK_GB}GB"
(( DISK_GB >= 8 )) && ok "disk: ${DISK_GB} GB free (project uses ~3.4 GB)" \
                    || warn "disk: only ${DISK_GB} GB free; keep >= 8 GB free (project uses ~3.4 GB)"
if (( MEM_KB < 5 * 1024 * 1024 )); then
  warn "less than 5 GB RAM visible. Kernel linking may run out of memory."
  if (( IS_WSL )); then
    echo "         Suggested C:\\Users\\<you>\\.wslconfig (create it yourself, then 'wsl --shutdown'):"
    echo "             [wsl2]"
    echo "             memory=5GB"
    echo "             swap=8GB"
  fi
else
  ok "memory is sufficient"
fi
# Recommended parallelism: one job per core, but never more than RAM/1.5GB allows.
JOBS=$(( CORES < (MEM_GB*2/3) ? CORES : (MEM_GB*2/3) ))
(( JOBS < 1 )) && JOBS=1
echo "  recommended make -j$JOBS (written to logs/jobs)"
echo "$JOBS" > "$REPO_ROOT/logs/jobs"

# ---------------------------------------------------------------------------
echo "== 3. Packages"
MISSING=()
for p in "${PKG_LIST[@]}"; do
  if dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q "install ok installed"; then
    :
  else
    MISSING+=("$p")
  fi
done
if (( ${#MISSING[@]} == 0 )); then
  ok "all ${#PKG_LIST[@]} packages installed"
else
  warn "missing: ${MISSING[*]}"
  if [[ "$MODE" == check ]]; then
    echo "  (--check mode: not installing)"
  else
    echo
    echo "  About to run (needs your sudo password):"
    echo "    sudo apt-get update"
    echo "    sudo apt-get install -y ${MISSING[*]}"
    if [[ "$MODE" != yes ]]; then
      read -r -p "  Proceed? [y/N] " ans
      [[ "$ans" =~ ^[Yy]$ ]] || { echo "  skipped."; MISSING=(); }
    fi
    if (( ${#MISSING[@]} )); then
      sudo apt-get update
      sudo apt-get install -y "${MISSING[@]}"
    fi
  fi
fi

# ---------------------------------------------------------------------------
echo "== 4. Tool verification (functional, not just 'is it on PATH')"
FAILS=0
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

# Verilator: actually compile and run a 2-line design.
cat > "$tmp/t.v" <<'EOF'
module t(input clk); initial begin $display("verilator-ok"); $finish; end endmodule
EOF
if command -v verilator >/dev/null && \
   (cd "$tmp" && verilator --binary -Wno-fatal t.v >/dev/null 2>&1 && ./obj_dir/Vt | grep -q verilator-ok); then
  ok "verilator $(verilator --version | awk '{print $2}') compiles and runs"
else bad "verilator"; FAILS=$((FAILS+1)); fi

# Icarus
if command -v iverilog >/dev/null && \
   (cd "$tmp" && iverilog -o t.vvp t.v && vvp t.vvp | grep -q verilator-ok); then
  ok "icarus $(iverilog -V 2>&1 | head -1 | awk '{print $4}') compiles and runs"
else bad "iverilog"; FAILS=$((FAILS+1)); fi

# Cross compiler: build a static aarch64 binary and check its ELF header.
printf 'int main(void){return 0;}\n' > "$tmp/a.c"
if command -v aarch64-linux-gnu-gcc >/dev/null && \
   aarch64-linux-gnu-gcc -static -o "$tmp/a" "$tmp/a.c" 2>/dev/null && \
   file "$tmp/a" 2>/dev/null | grep -q "ARM aarch64"; then
  ok "aarch64-linux-gnu-gcc $(aarch64-linux-gnu-gcc -dumpfullversion) produces ARM64 ELF"
elif command -v aarch64-linux-gnu-gcc >/dev/null && aarch64-linux-gnu-gcc -static -o "$tmp/a" "$tmp/a.c" 2>/dev/null; then
  ok "aarch64-linux-gnu-gcc $(aarch64-linux-gnu-gcc -dumpfullversion) builds (install 'file' to check ELF type)"
else bad "aarch64 cross compiler"; FAILS=$((FAILS+1)); fi

for t in dtc bison flex python3 git make yosys gdb-multiarch mkimage; do
  command -v $t >/dev/null && ok "$t" || { bad "$t"; FAILS=$((FAILS+1)); }
done
python3 -c "import matplotlib" 2>/dev/null && ok "matplotlib" || { bad "matplotlib"; FAILS=$((FAILS+1)); }
python3 -c "import pytest" 2>/dev/null && ok "pytest $(python3 -m pytest --version 2>&1 | awk '{print $2}')" \
                                      || { bad "pytest"; FAILS=$((FAILS+1)); }
if command -v gtkwave >/dev/null; then
  if [[ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]]; then ok "gtkwave (display available)"
  else warn "gtkwave installed but no display; on WSL use Windows 11 WSLg"; fi
else bad "gtkwave"; FAILS=$((FAILS+1)); fi

# QEMU is built from source in Milestone 3 (custom devices must live in-tree).
if [[ -x "$REPO_ROOT/qemu/src/build/qemu-system-aarch64" ]]; then
  ok "custom qemu: $("$REPO_ROOT/qemu/src/build/qemu-system-aarch64" --version | head -1)"
else
  echo "  [ -- ] custom QEMU not built yet (Milestone 3: scripts/build_qemu.sh)"
fi

# ---------------------------------------------------------------------------
{
  echo "vSoC-Bringup environment report"
  echo "generated: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "os: ${PRETTY_NAME}  kernel: $(uname -r)  wsl: $IS_WSL"
  echo "cores: $CORES  ram_gb: $MEM_GB  swap_gb: $((SWAP_KB/1024/1024))  free_disk_gb: $DISK_GB  make_jobs: $JOBS"
  for t in gcc verilator aarch64-linux-gnu-gcc dtc bison flex python3 git; do
    printf '%-22s %s\n' "$t" "$($t --version 2>/dev/null | head -1 || echo MISSING)"
  done
  printf '%-22s %s\n' iverilog "$(iverilog -V 2>&1 | head -1)"
  printf '%-22s %s\n' gtkwave "$(dpkg-query -W -f='${Version}' gtkwave 2>/dev/null || echo MISSING)"
  echo "verification_failures: $FAILS"
} > "$REPORT"
echo
echo "Report written to ${REPORT#$REPO_ROOT/}"
if (( FAILS )); then echo "RESULT: FAIL ($FAILS tool checks failed)"; exit 1; fi
echo "RESULT: PASS"
