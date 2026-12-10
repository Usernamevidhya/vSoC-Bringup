#!/usr/bin/env bash
# Build the out-of-tree driver and the user-space tool for the ARM64 guest,
# then refresh the initramfs so the next boot contains them.
#
#   scripts/build_driver.sh            build driver + vsoc_test + initramfs
#   scripts/build_driver.sh --clean    clean first
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="$ROOT/boot/build/linux"
[[ -f "$KDIR/Module.symvers" ]] || { echo "kernel not built: scripts/build_boot_chain.sh kernel"; exit 1; }
if [[ "${1:-}" == "--clean" ]]; then
    make -C "$ROOT/driver" clean >/dev/null; make -C "$ROOT/userspace" clean >/dev/null
fi
echo "== driver (W=1, against $(cat "$KDIR/include/config/kernel.release"))"
make -C "$ROOT/driver" KDIR="$KDIR" 2>&1 | tee "$ROOT/logs/driver_build.log" | grep -E "warning:|error:|ERROR:" && {
    echo "driver build produced warnings/errors (see logs/driver_build.log)"; exit 1; } || true
[[ -f "$ROOT/driver/vsoc_pcie.ko" ]] || { echo "vsoc_pcie.ko not produced"; exit 1; }
vermagic=$(aarch64-linux-gnu-objcopy -O binary --only-section=.modinfo "$ROOT/driver/vsoc_pcie.ko" /dev/stdout \
           | tr '\0' '\n' | sed -n 's/^vermagic=//p')
echo "  vsoc_pcie.ko  vermagic: $vermagic"
echo "== vsoc_test (static aarch64)"
make -C "$ROOT/userspace" 2>&1 | grep -E "warning:|error:" && exit 1 || true
echo "  $(file -b "$ROOT/userspace/vsoc_test" | cut -d, -f1-2,4)"
"$ROOT/scripts/build_boot_chain.sh" initramfs | grep initramfs.cpio
