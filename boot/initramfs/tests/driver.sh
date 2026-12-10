#!/bin/sh
# Milestones 5-7: load the driver and exercise every user-visible feature.
# Prints "CHECK <name> PASS|FAIL" per step and a final RESULT line.
FAILS=0
check() {  # check <name> <command...>
    name=$1; shift
    echo "=== $name: $*"
    if "$@"; then echo "CHECK $name PASS"; else echo "CHECK $name FAIL"; FAILS=$((FAILS + 1)); fi
}
D=/sys/kernel/debug/vsoc0
DMA=/sys/kernel/debug/dma-api

check insmod insmod /opt/vsoc/modules/vsoc_pcie.ko ${VSOC_MODARGS}
dmesg | grep -E "vsoc_pcie|vsoc" | tail -6
check devnode test -c /dev/vsoc0
check bound sh -c 'readlink /sys/bus/pci/devices/0000:01:00.0/driver | grep -q vsoc_pcie'
check msi_enabled sh -c 'lspci -vv -s 01:00.0 | grep -q "MSI: Enable+"'
check info vsoc_test info
check registers vsoc_test registers
check dma_random vsoc_test dma -n 24
check dma_max vsoc_test dma -n 2 -l 65536
check dma_min vsoc_test dma -n 4 -l 4
check batch vsoc_test batch -n 32 -l 2048
check irq_poll vsoc_test irq -n 24
check ring_mmap vsoc_test ring
echo "=== debugfs"
for f in stats irq_latency regs; do echo "--- $D/$f"; cat $D/$f; done
check debugfs_regs sh -c "grep -q 'ID_VER        0x56430100' $D/regs"
check fault_crc vsoc_test fault crc
check fault_delay vsoc_test fault delay
check fault_stall vsoc_test fault stall
check fault_clkgate vsoc_test fault clkgate
check fault_dropirq vsoc_test fault dropirq
# runtime PM: idle -> engine clock gated, next access resumes it
sleep 0.3
check rpm_suspended sh -c 'test "$(cat /sys/bus/pci/devices/0000:01:00.0/power/runtime_status)" = suspended'
check rpm_resume_xfer vsoc_test dma -n 1 -l 64
check rpm_counts sh -c "grep -q 'runtime_suspends *[1-9]' $D/stats && grep -q 'runtime_resumes *[1-9]' $D/stats"
check stats vsoc_test stats
# invalid input must be rejected, not crash
check bad_len sh -c '! vsoc_test dma -n 1 -l 6 2>/dev/null'
echo "=== DMA-API debug: error_count=$(cat $DMA/error_count)"
check dma_api_clean sh -c "test \$(cat $DMA/error_count) -eq 0"
# unload + reload: remove() path and re-probe
check rmmod rmmod vsoc_pcie
check devnode_gone sh -c '! test -e /dev/vsoc0'
check reinsmod insmod /opt/vsoc/modules/vsoc_pcie.ko
check dma_after_reload vsoc_test dma -n 4
dmesg | grep -iE "vsoc|dma-api|WARNING|BUG|Oops" | tail -15
echo "RESULT driver failures=$FAILS"
[ $FAILS -eq 0 ]
