#!/bin/sh
# Milestone 4: the guest enumerates the virtual PCIe device.
echo "=== lspci -nn"
lspci -nn
echo "=== lspci -vvv -d 1234:5643"
lspci -vvv -d 1234:5643
echo "=== lspci -t"
lspci -t
# Raw register values, independent of lspci's formatting. (pciutils 3.15.0
# prints "pin B" for INTERRUPT_PIN=1 -- see docs/QEMU_INTEGRATION.md.)
echo "RAWCFG vendor=$(setpci -s 01:00.0 VENDOR_ID.w) device=$(setpci -s 01:00.0 DEVICE_ID.w)" \
     "class=$(setpci -s 01:00.0 CLASS_DEVICE.w) rev=$(setpci -s 01:00.0 REVISION.b)" \
     "pin=$(setpci -s 01:00.0 INTERRUPT_PIN.b) bar0=$(setpci -s 01:00.0 BASE_ADDRESS_0.l)"
exit 0
