#!/bin/sh
# INTx fallback: same data path, legacy level interrupt instead of MSI.
FAILS=0
check() { name=$1; shift; echo "=== $name: $*"; if "$@"; then echo "CHECK $name PASS"; else echo "CHECK $name FAIL"; FAILS=$((FAILS+1)); fi; }
check insmod insmod /opt/vsoc/modules/vsoc_pcie.ko force_intx=1
check intx_mode sh -c 'vsoc_test info | grep -q "irq            INTx"'
check msi_disabled sh -c 'lspci -vv -s 01:00.0 | grep -q "MSI: Enable-"'
check dma vsoc_test dma -n 16
check batch vsoc_test batch -n 16 -l 1024
check irq_poll vsoc_test irq -n 16
grep -E "vsoc|CPU0" /proc/interrupts
echo "RESULT driver_intx failures=$FAILS"
[ $FAILS -eq 0 ]
