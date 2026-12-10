#!/usr/bin/env bash
# =============================================================================
# Boot the ARM64 guest with the vsoc-pci device backed by the Verilator RTL.
#
#   scripts/run_qemu.sh [options]
#
#   --mode direct|uboot|tfa   boot path (default: tfa)
#        direct : QEMU loads Linux itself; kernel entered at EL1
#        uboot  : QEMU -> U-Boot (EL2) -> Linux
#        tfa    : TF-A BL1/BL2/BL31 (EL3) -> U-Boot (EL2) -> Linux
#   --run NAME          run /opt/vsoc/tests/NAME.sh in the guest, then power off
#   --append "ARGS"     extra kernel command-line arguments
#   --log FILE          serial console log (default logs/boot_<mode>[_<run>].log)
#   --bridge-log FILE   RTL-side MMIO/DMA/IRQ transaction log
#   --vcd FILE          RTL waveform (first 2M cycles)
#   --no-device         boot without vsoc-pci
#   --trace PATTERN     QEMU trace events (e.g. 'vsoc_*'), written to <log>.qemu-trace
#   --timeout SEC       kill QEMU after SEC seconds (default 300)
#
# Exit status: 0 if the guest reached its end (autorun rc=0, or interactive
# session ended), 1 otherwise. With --run, the guest test's rc is checked.
# =============================================================================
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/boot/out"
QEMU="$ROOT/qemu/src/build/qemu-system-aarch64"
BRIDGE="$ROOT/sim/build/vsoc_bridge"

MODE=tfa RUN="" APPEND="" LOG="" BLOG="" VCD="" DEVICE=1 TRACE="" TIMEOUT=300
while (( $# )); do
    case "$1" in
        --mode) MODE=$2; shift ;;
        --run) RUN=$2; shift ;;
        --append) APPEND=$2; shift ;;
        --log) LOG=$2; shift ;;
        --bridge-log) BLOG=$2; shift ;;
        --vcd) VCD=$2; shift ;;
        --no-device) DEVICE=0 ;;
        --trace) TRACE=$2; shift ;;
        --timeout) TIMEOUT=$2; shift ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) echo "unknown option $1"; exit 2 ;;
    esac
    shift
done

for f in "$QEMU" "$OUT/Image" "$OUT/initramfs.cpio.gz"; do
    [[ -e "$f" ]] || { echo "missing $f (run scripts/build_qemu.sh / build_boot_chain.sh)"; exit 2; }
done
[[ -z "$LOG" ]] && LOG="$ROOT/logs/boot_${MODE}${RUN:+_$RUN}.log"
mkdir -p "$(dirname "$LOG")"

WORK=$(mktemp -d /tmp/vsoc-run.XXXXXX)
BRIDGE_PID=""
cleanup() {
    if [[ -n "$BRIDGE_PID" ]] && kill -0 "$BRIDGE_PID" 2>/dev/null; then
        kill -TERM "$BRIDGE_PID" 2>/dev/null; wait "$BRIDGE_PID" 2>/dev/null
    fi
    [[ -f "$WORK/bridge.out" ]] && { echo "--- bridge"; cat "$WORK/bridge.out"; } >> "$LOG"
    rm -rf "$WORK"
}
trap cleanup EXIT

CMDLINE="console=ttyAMA0 panic=-1 ${RUN:+vsoc.run=$RUN} $APPEND"
MACHINE="virt,gic-version=3"
ARGS=(-cpu cortex-a57 -smp 2 -m 1G -nographic -nic none -no-reboot)

if (( DEVICE )); then
    [[ -x "$BRIDGE" ]] || { echo "missing $BRIDGE (make -C sim bridge)"; exit 2; }
    BARGS=(--socket "$WORK/vsoc.sock")
    [[ -n "$BLOG" ]] && BARGS+=(--log "$BLOG")
    [[ -n "$VCD" ]] && BARGS+=(--vcd "$VCD" --vcd-cycles 2000000)
    "$BRIDGE" "${BARGS[@]}" > "$WORK/bridge.out" 2>&1 &
    BRIDGE_PID=$!
    for _ in $(seq 100); do [[ -S "$WORK/vsoc.sock" ]] && break; sleep 0.05; done
    ARGS+=(-device pcie-root-port,id=rp0,chassis=1,addr=1.0
           -device "vsoc-pci,id=vsoc0,bus=rp0,socket=$WORK/vsoc.sock")
fi
[[ -n "$TRACE" ]] && ARGS+=(-trace "enable=$TRACE,file=$LOG.qemu-trace")

uboot_payload() {
    # U-Boot script: kernel command line + booti. Loaded at ${scriptaddr}.
    cat > "$WORK/boot.cmd" <<EOF
echo "vsoc: booting Linux from U-Boot"
setenv bootargs "$CMDLINE"
booti 0x40400000 0x44000000 \${fdtcontroladdr}
EOF
    mkimage -A arm64 -T script -C none -n vsoc-boot -d "$WORK/boot.cmd" "$WORK/boot.scr" > /dev/null
    ARGS+=(-device "loader,file=$WORK/boot.scr,addr=0x40200000,force-raw=on"
           -device "loader,file=$OUT/Image,addr=0x40400000,force-raw=on"
           -device "loader,file=$OUT/initramfs.uimg,addr=0x44000000,force-raw=on")
}

case "$MODE" in
    direct)
        ARGS+=(-kernel "$OUT/Image" -initrd "$OUT/initramfs.cpio.gz" -append "$CMDLINE") ;;
    uboot)
        MACHINE+=",virtualization=on"
        ARGS+=(-bios "$OUT/u-boot.bin"); uboot_payload ;;
    tfa)
        [[ -f "$OUT/flash.bin" ]] || { echo "missing flash.bin (build_boot_chain.sh tfa)"; exit 2; }
        MACHINE+=",secure=on,virtualization=on"
        ARGS+=(-bios "$OUT/flash.bin"); uboot_payload ;;
    *) echo "bad --mode $MODE"; exit 2 ;;
esac

{
    echo "### vSoC-Bringup run $(date -u +%Y-%m-%dT%H:%M:%SZ) mode=$MODE run=${RUN:-interactive}"
    echo "### qemu-system-aarch64 -M $MACHINE ${ARGS[*]}"
} > "$LOG"

if [[ -n "$RUN" ]]; then
    timeout --foreground -k 5 "$TIMEOUT" "$QEMU" -M "$MACHINE" "${ARGS[@]}" < /dev/null 2>&1 \
        | tr -d '\r' | tee -a "$LOG"
    rc=${PIPESTATUS[0]}
    if (( rc == 124 )); then echo "### TIMEOUT after ${TIMEOUT}s" | tee -a "$LOG"; exit 1; fi
    if grep -q "VSOC-AUTORUN-EXIT $RUN rc=0" "$LOG"; then exit 0; fi
    exit 1
else
    "$QEMU" -M "$MACHINE" "${ARGS[@]}" 2>&1 | tee -a "$LOG"
fi
