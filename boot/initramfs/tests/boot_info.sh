#!/bin/sh
# Milestone 4: facts about the boot, printed in a fixed format for the tests.
echo "BOOTINFO kernel=$(uname -r)"
echo "BOOTINFO cpus=$(grep -c ^processor /proc/cpuinfo)"
echo "BOOTINFO entry_el=$(dmesg | grep -o 'started at EL[0-9]' | head -1 | cut -c12-)"
echo "BOOTINFO gic=$(dmesg | grep -o 'GICv3: [0-9]* SPIs implemented' | head -1)"
echo "BOOTINFO its=$(dmesg | grep -c 'ITS@')"
echo "BOOTINFO psci=$(dmesg | grep -o 'PSCIv[0-9.]* detected in firmware' | head -1)"
echo "BOOTINFO console=$(dmesg | grep -o 'ttyAMA0 at MMIO[^,]*' | head -1)"
for o in PCI PCI_MSI PCI_HOST_GENERIC ARM_GIC_V3_ITS DEBUG_FS FTRACE FUNCTION_TRACER \
         FUNCTION_GRAPH_TRACER TRACEPOINTS DMA_API_DEBUG MODULES DMADEVICES DMA_ENGINE; do
    v=$(zcat /proc/config.gz | grep "^CONFIG_$o=" | cut -d= -f2)
    echo "BOOTINFO config_$o=${v:-n}"
done
exit 0
