"""
GDB cross-check of the exception-level hand-offs, independent of any log
message: attach gdb-multiarch to QEMU's gdbstub and read PSTATE (cpsr) at
  * the reset vector               -> TF-A BL1 at EL3
  * the BL33 entry (0x60000000)    -> U-Boot at EL2
  * start_kernel                   -> Linux C code at EL1 (entered at EL2,
                                      dropped to EL1 by the hyp stub; no VHE
                                      on cortex-a57)
"""
import os
import re
import shutil
import socket
import subprocess
import tempfile

import pytest

from lib.vsoc_env import QEMU, ROOT, require

OUT = os.path.join(ROOT, "boot", "out")
VMLINUX = os.path.join(ROOT, "boot", "build", "linux", "vmlinux")
BL33_ENTRY = 0x60000000          # TF-A plat/qemu NS_IMAGE_OFFSET


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


@pytest.mark.skipif(shutil.which("gdb-multiarch") is None, reason="gdb-multiarch not installed")
def test_exception_levels_via_gdb(tmp_path):
    require(VMLINUX, "build the kernel")
    cmd = tmp_path / "boot.cmd"
    cmd.write_text('setenv bootargs "console=ttyAMA0 panic=-1"\n'
                   "booti 0x40400000 0x44000000 ${fdtcontroladdr}\n")
    scr = tmp_path / "boot.scr"
    subprocess.run(["mkimage", "-A", "arm64", "-T", "script", "-C", "none", "-d", str(cmd), str(scr)],
                   check=True, capture_output=True)
    port = free_port()
    qemu = subprocess.Popen(
        [QEMU, "-M", "virt,gic-version=3,secure=on,virtualization=on", "-cpu", "cortex-a57",
         "-smp", "2", "-m", "1G", "-nographic", "-nic", "none", "-no-reboot",
         "-bios", f"{OUT}/flash.bin",
         "-device", f"loader,file={scr},addr=0x40200000,force-raw=on",
         "-device", f"loader,file={OUT}/Image,addr=0x40400000,force-raw=on",
         "-device", f"loader,file={OUT}/initramfs.uimg,addr=0x44000000,force-raw=on",
         "-gdb", f"tcp:127.0.0.1:{port}", "-S"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        g = subprocess.run(
            ["gdb-multiarch", "-q", "-batch", "-nx", VMLINUX,
             "-ex", "set architecture aarch64",
             "-ex", f"target remote 127.0.0.1:{port}",
             "-ex", "echo STOP reset\\n", "-ex", "info registers cpsr", "-ex", "p/x $pc",
             "-ex", f"hbreak *0x{BL33_ENTRY:x}", "-ex", "continue",
             "-ex", "echo STOP bl33\\n", "-ex", "info registers cpsr", "-ex", "p/x $pc",
             "-ex", "delete", "-ex", "hbreak start_kernel", "-ex", "continue",
             "-ex", "echo STOP start_kernel\\n", "-ex", "info registers cpsr",
             "-ex", "info symbol $pc", "-ex", "kill"],
            capture_output=True, text=True, timeout=120)
    finally:
        qemu.kill()
        qemu.wait()
    out = g.stdout
    with open(os.path.join(ROOT, "logs", "gdb_exception_levels.log"), "w") as f:
        f.write(out)
    els = re.findall(r"STOP (\w+)\n.*?EL=(\d)", out, re.S)
    assert dict(els) == {"reset": "3", "bl33": "2", "start_kernel": "1"}, out
    assert "start_kernel in section .init.text" in out
