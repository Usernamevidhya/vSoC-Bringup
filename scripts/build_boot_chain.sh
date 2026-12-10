#!/usr/bin/env bash
# =============================================================================
# Build the ARM64 boot chain for the QEMU 'virt' machine.
#
#   scripts/build_boot_chain.sh [stage ...]
#
# stages (default: all, in this order):
#   kernel     Linux $LINUX_TAG, allnoconfig + boot/configs/vsoc_virt.config
#   userland   static BusyBox + pciutils (lspci/setpci) for the initramfs
#   uboot      U-Boot $UBOOT_TAG, qemu_arm64_defconfig + boot/configs/uboot.config
#   tfa        TF-A $TFA_TAG, PLAT=qemu, BL33=U-Boot -> boot/out/flash.bin
#   initramfs  boot/out/initramfs.cpio.gz (+ driver/userspace if already built)
#
# Outputs in boot/out/: Image, initramfs.cpio.gz, initramfs.uimg, u-boot.bin,
# flash.bin, linux.config. Every stage is incremental.
# =============================================================================
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$ROOT/scripts/versions.env"
JOBS=$(cat "$ROOT/logs/jobs" 2>/dev/null || nproc)
SRC="$ROOT/boot/src"
BLD="$ROOT/boot/build"
OUT="$ROOT/boot/out"
LOG="$ROOT/logs/boot_build"
CC="$CROSS_COMPILE"
mkdir -p "$BLD" "$OUT" "$LOG"
[[ -d "$SRC/linux" ]] || "$ROOT/scripts/fetch_sources.sh"

step() { printf '\n== %s\n' "$*"; }
run_logged() {  # run_logged <logname> cmd...
    local name=$1; shift
    if ! "$@" > "$LOG/$name.log" 2>&1; then
        echo "FAILED: $* (see logs/boot_build/$name.log)"; tail -25 "$LOG/$name.log"; exit 1
    fi
}

# ---------------------------------------------------------------- kernel
stage_kernel() {
    step "kernel $LINUX_TAG"
    local K="$BLD/linux" frag="$ROOT/boot/configs/vsoc_virt.config"
    local stamp; stamp=$(sha256sum "$frag" | cut -c1-16)
    mkdir -p "$K"
    if [[ ! -f "$K/.config" || "$(cat "$K/.vsoc_frag" 2>/dev/null)" != "$stamp" ]]; then
        run_logged kernel_config make -C "$SRC/linux" O="$K" ARCH=arm64 CROSS_COMPILE="$CC" \
            KCONFIG_ALLCONFIG="$frag" allnoconfig
        echo "$stamp" > "$K/.vsoc_frag"
    fi
    # every option the fragment sets to y must survive Kconfig dependency resolution
    local missing=0
    while read -r line; do
        [[ "$line" =~ ^CONFIG_[A-Z0-9_]+=y$ ]] || continue
        grep -qx "$line" "$K/.config" || { echo "  MISSING after Kconfig: $line"; missing=1; }
    done < "$frag"
    (( missing == 0 )) || exit 1
    echo "  config: all $(grep -c '^CONFIG_.*=y$' "$frag") required options present"
    run_logged kernel_build make -C "$SRC/linux" O="$K" ARCH=arm64 CROSS_COMPILE="$CC" -j"$JOBS" Image modules
    cp "$K/arch/arm64/boot/Image" "$OUT/Image"
    cp "$K/.config" "$OUT/linux.config"
    echo "  $(file -b "$OUT/Image" | cut -d, -f1-2), $(du -h "$OUT/Image" | cut -f1)"
    echo "  $(cat "$K/include/config/kernel.release")"
}

# ---------------------------------------------------------------- userland
stage_userland() {
    step "BusyBox $BUSYBOX_TAG + pciutils $PCIUTILS_TAG (static aarch64)"
    local B="$BLD/busybox"
    mkdir -p "$B"
    if [[ ! -f "$B/.config" ]]; then
        run_logged busybox_config make -C "$SRC/busybox" O="$B" ARCH=arm64 CROSS_COMPILE="$CC" defconfig
        # static; drop applets that do not build against current kernel headers
        sed -i 's/^# CONFIG_STATIC is not set/CONFIG_STATIC=y/;
                s/^CONFIG_TC=y/# CONFIG_TC is not set/;
                s/^CONFIG_SHA1_HWACCEL=y/# CONFIG_SHA1_HWACCEL is not set/;
                s/^CONFIG_SHA256_HWACCEL=y/# CONFIG_SHA256_HWACCEL is not set/' "$B/.config"
        # 'yes' is killed by SIGPIPE when make finishes; with pipefail that
        # would abort the script (exit 141), so its status is ignored.
        { yes "" || true; } | make -C "$SRC/busybox" O="$B" ARCH=arm64 CROSS_COMPILE="$CC" oldconfig > /dev/null
    fi
    run_logged busybox_build make -C "$SRC/busybox" O="$B" ARCH=arm64 CROSS_COMPILE="$CC" -j"$JOBS"
    local P="$BLD/pciutils/src"
    mkdir -p "$P"
    cp -au "$SRC/pciutils/." "$P/"
    run_logged pciutils_build make -C "$P" CROSS_COMPILE="$CC" HOST=aarch64-linux ZLIB=no DNS=no \
        HWDB=no LIBKMOD=no SHARED=no LDFLAGS=-static -j"$JOBS" lspci setpci
    echo "  busybox: $(file -b "$B/busybox" | cut -d, -f1-2,4)"
    echo "  lspci:   $(file -b "$P/lspci" | cut -d, -f1-2,4)"
}

# ---------------------------------------------------------------- U-Boot
stage_uboot() {
    step "U-Boot $UBOOT_TAG"
    local U="$BLD/u-boot"
    mkdir -p "$U"
    run_logged uboot_config make -C "$SRC/u-boot" O="$U" CROSS_COMPILE="$CC" qemu_arm64_defconfig
    cat "$ROOT/boot/configs/uboot.config" >> "$U/.config"
    run_logged uboot_olddef make -C "$SRC/u-boot" O="$U" CROSS_COMPILE="$CC" olddefconfig
    grep -q '^CONFIG_BOOTCOMMAND="source ${scriptaddr}"' "$U/.config" || { echo "BOOTCOMMAND not applied"; exit 1; }
    run_logged uboot_build make -C "$SRC/u-boot" O="$U" CROSS_COMPILE="$CC" -j"$JOBS"
    cp "$U/u-boot.bin" "$OUT/u-boot.bin"
    echo "  u-boot.bin $(du -h "$OUT/u-boot.bin" | cut -f1)"
}

# ---------------------------------------------------------------- TF-A
stage_tfa() {
    step "TF-A $TFA_TAG (PLAT=qemu, BL33=U-Boot)"
    [[ -f "$OUT/u-boot.bin" ]] || stage_uboot
    local T="$BLD/tf-a"
    # QEMU_USE_GIC_DRIVER must match the machine's gic-version=3 (the ITS
    # needed for MSI exists only on GICv3). TF-A's default is the GICv2
    # driver, which asserts in BL31 on a GICv3 machine.
    run_logged tfa_build make -C "$SRC/tf-a" BUILD_BASE="$T" CROSS_COMPILE="$CC" PLAT=qemu DEBUG=0 \
        QEMU_USE_GIC_DRIVER=QEMU_GICV3 BL33="$OUT/u-boot.bin" -j"$JOBS" all fip
    local R="$T/qemu/release"
    rm -f "$OUT/flash.bin"
    # BL1 at the reset vector of secure flash, FIP at 256 KiB (TF-A docs/plat/qemu.rst)
    dd if="$R/bl1.bin" of="$OUT/flash.bin" bs=4096 conv=notrunc status=none
    dd if="$R/fip.bin" of="$OUT/flash.bin" seek=64 bs=4096 conv=notrunc status=none
    echo "  flash.bin $(du -h "$OUT/flash.bin" | cut -f1) (bl1 + fip: bl2, bl31, bl33=u-boot)"
}

# ---------------------------------------------------------------- initramfs
stage_initramfs() {
    step "initramfs"
    local I="$BLD/initramfs"
    rm -rf "$I"
    mkdir -p "$I"/{bin,sbin,usr/bin,usr/share/misc,proc,sys,dev,tmp,etc,opt/vsoc/bin,opt/vsoc/tests,opt/vsoc/modules}
    cp "$BLD/busybox/busybox" "$I/bin/busybox"
    ln -s busybox "$I/bin/sh"      # /init's interpreter must exist before busybox --install
    cp "$BLD/pciutils/src/lspci" "$BLD/pciutils/src/setpci" "$I/bin/"
    [[ -f /usr/share/misc/pci.ids ]] && cp /usr/share/misc/pci.ids "$I/usr/share/misc/"
    cp "$ROOT/boot/initramfs/init" "$I/init"
    cp "$ROOT"/boot/initramfs/tests/*.sh "$I/opt/vsoc/tests/"
    local extra=""
    if [[ -f "$ROOT/driver/vsoc_pcie.ko" ]]; then
        cp "$ROOT/driver/vsoc_pcie.ko" "$I/opt/vsoc/modules/"; extra+=" vsoc_pcie.ko"
    fi
    for f in "$ROOT"/driver/vsoc_pcie_*.ko; do
        [[ -f "$f" ]] && { cp "$f" "$I/opt/vsoc/modules/"; extra+=" $(basename "$f")"; }
    done
    if [[ -f "$ROOT/userspace/vsoc_test" ]]; then
        cp "$ROOT/userspace/vsoc_test" "$I/opt/vsoc/bin/"; extra+=" vsoc_test"
    fi
    chmod +x "$I/init" "$I"/opt/vsoc/tests/*.sh
    (cd "$I" && find . | LC_ALL=C sort | cpio -o -H newc --quiet --owner=0:0 | gzip -9 > "$OUT/initramfs.cpio.gz")
    mkimage -A arm64 -O linux -T ramdisk -C none -n vsoc-initramfs \
        -d "$OUT/initramfs.cpio.gz" "$OUT/initramfs.uimg" > /dev/null
    echo "  initramfs.cpio.gz $(du -h "$OUT/initramfs.cpio.gz" | cut -f1)${extra:+ with$extra}"
}

STAGES=("$@")
(( ${#STAGES[@]} )) || STAGES=(kernel userland uboot tfa initramfs)
for s in "${STAGES[@]}"; do
    case "$s" in
        kernel|userland|uboot|tfa|initramfs) "stage_$s" ;;
        *) echo "unknown stage: $s"; exit 2 ;;
    esac
done
echo
echo "boot/out:"; ls -la "$OUT" | tail -n +2
