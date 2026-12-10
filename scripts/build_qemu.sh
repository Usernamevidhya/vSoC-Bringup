#!/usr/bin/env bash
# =============================================================================
# Build QEMU (aarch64-softmmu only) with the vsoc-pci device compiled in.
#
#   scripts/build_qemu.sh            integrate + configure (first time) + build
#   scripts/build_qemu.sh --check    only verify the device is registered
#
# The device source stays in this repository (qemu/hw/misc/vsoc_pci.c);
# the script symlinks it into the QEMU tree and adds one Kconfig entry, one
# meson line and the trace events, each guarded so re-running is a no-op.
# Output: qemu/src/build/qemu-system-aarch64
# =============================================================================
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$ROOT/scripts/versions.env"
SRC="$ROOT/qemu/src"
BUILD="$SRC/build"
JOBS=$(cat "$ROOT/logs/jobs" 2>/dev/null || nproc)

[[ -d "$SRC" ]] || "$ROOT/scripts/fetch_sources.sh"

integrate() {
    local misc="$SRC/hw/misc"
    ln -sfn "$ROOT/qemu/hw/misc/vsoc_pci.c"       "$misc/vsoc_pci.c"
    ln -sfn "$ROOT/include/vsoc_regs.h"           "$misc/vsoc_regs.h"
    ln -sfn "$ROOT/include/vsoc_bridge_proto.h"   "$misc/vsoc_bridge_proto.h"

    if ! grep -q "^config VSOC_PCI" "$misc/Kconfig"; then
        cat >> "$misc/Kconfig" <<'EOF'

config VSOC_PCI
    bool
    default y if PCI_DEVICES
    depends on PCI && MSI_NONBROKEN
EOF
        echo "  Kconfig: added VSOC_PCI"
    fi
    if ! grep -q "vsoc_pci.c" "$misc/meson.build"; then
        echo "system_ss.add(when: 'CONFIG_VSOC_PCI', if_true: files('vsoc_pci.c'))" >> "$misc/meson.build"
        echo "  meson.build: added vsoc_pci.c"
    fi
    if ! grep -q "^# vsoc_pci.c" "$misc/trace-events"; then
        cat >> "$misc/trace-events" <<'EOF'

# vsoc_pci.c
vsoc_mmio_read(uint64_t off, uint32_t val) "off=0x%03" PRIx64 " val=0x%08x"
vsoc_mmio_write(uint64_t off, uint32_t val) "off=0x%03" PRIx64 " val=0x%08x"
vsoc_dma_read(uint64_t addr, uint32_t val, int res) "bus_addr=0x%" PRIx64 " val=0x%08x res=%d"
vsoc_dma_write(uint64_t addr, uint32_t val, int res) "bus_addr=0x%" PRIx64 " val=0x%08x res=%d"
vsoc_msi(uint32_t vector, int enabled, uint64_t rtl_cycle) "vector=%u msi_enabled=%d rtl_cycle=%" PRIu64
vsoc_intx(int level) "level=%d"
vsoc_reset(void) "PCI reset forwarded to RTL"
EOF
        echo "  trace-events: added vsoc_* events"
    fi
}

configure() {
    mkdir -p "$BUILD"
    (cd "$BUILD" && ../configure --target-list=aarch64-softmmu \
        --disable-docs --disable-werror --disable-rust --disable-gtk --disable-sdl \
        --disable-vnc --disable-opengl --disable-spice --disable-curses --disable-xen \
        --disable-kvm --enable-fdt=system --disable-slirp --disable-libusb \
        --disable-capstone --disable-guest-agent --disable-tools \
        --enable-trace-backends=log)
}

check() {
    local q="$BUILD/qemu-system-aarch64"
    [[ -x "$q" ]] || { echo "QEMU not built"; return 1; }
    "$q" --version | head -1
    if "$q" -M virt -device help 2>/dev/null | grep -q '"vsoc-pci"'; then
        echo "vsoc-pci: registered"
        "$q" -M virt -device vsoc-pci,help 2>/dev/null | sed 's/^/    /'
    else
        echo "vsoc-pci: NOT registered"; return 1
    fi
}

if [[ "${1:-}" == "--check" ]]; then check; exit; fi

echo "== integrating vsoc-pci into $(basename "$SRC") ($QEMU_TAG)"
integrate
if [[ ! -f "$BUILD/build.ninja" ]]; then
    echo "== configuring"
    configure > "$ROOT/logs/qemu_configure.log" 2>&1 || { tail -30 "$ROOT/logs/qemu_configure.log"; exit 1; }
fi
echo "== building with -j$JOBS"
ninja -C "$BUILD" -j"$JOBS" qemu-system-aarch64 > "$ROOT/logs/qemu_build.log" 2>&1 || {
    grep -E "error|Error" -A3 "$ROOT/logs/qemu_build.log" | head -40; exit 1; }
check
