"""
Milestone 3: QEMU vsoc-pci device + Verilator bridge, tested without a guest OS.

QEMU runs with the qtest accelerator, so the test itself plays the role of
firmware/driver: it enumerates the device through ECAM, programs BAR0 and
drives DMA into guest RAM. Every check reads real state back from QEMU
(config space, guest memory, device statistics) or the RTL (registers).
"""
import os
import shutil
import subprocess

import pytest

from lib.vsoc_env import (CLK_EN, DFLAG_DONE, DFLAG_IOC, DFLAG_OWN, DEVICE_ID, GATED, ID_VER_VALUE,
                          MMIO32_BASE, QEMU, ROOT, VENDOR_ID, Bridge, Device, PciEcam,
                          QtestMachine, cleanup, crc32, tmpdir)


@pytest.fixture
def rig(request):
    d = tmpdir("vsoc-qt-")
    wave = os.path.join(ROOT, "waveforms", f"qemu_{request.node.name}.vcd")
    br = Bridge(d, vcd=wave, log=os.path.join(d, "bridge.log"))
    m = QtestMachine(d, br.sock, trace=True)
    pci = PciEcam(m)
    yield m, pci, br, d
    qemu_log = m.close()
    br_out = br.stop()
    # keep the evidence: RTL-side transaction log, QEMU trace, bridge stats
    keep = os.path.join(ROOT, "logs", "qemu_tests")
    os.makedirs(keep, exist_ok=True)
    name = request.node.name
    shutil.copy(os.path.join(d, "bridge.log"), os.path.join(keep, f"{name}.bridge.log"))
    with open(os.path.join(keep, f"{name}.qemu.log"), "w") as f:
        f.write(qemu_log + "\n--- bridge ---\n" + br_out)
    cleanup(d)


def test_dtb_layout(tmp_path):
    """The ECAM and MMIO constants the tests rely on come from QEMU's own DTB."""
    dtb = tmp_path / "virt.dtb"
    subprocess.run([QEMU, "-M", f"virt,gic-version=3,dumpdtb={dtb}", "-cpu", "cortex-a57",
                    "-m", "5G", "-nic", "none", "-display", "none"], check=True,
                   capture_output=True)
    dts = subprocess.run(["dtc", "-I", "dtb", "-O", "dts", str(dtb)], capture_output=True,
                         text=True).stdout
    assert "reg = <0x40 0x10000000 0x00 0x10000000>;" in dts, "high ECAM at 0x40_1000_0000"
    assert "0x2000000 0x00 0x10000000 0x00 0x10000000" in dts, "32-bit MMIO window at 0x1000_0000"
    assert "msi-map" in dts and "its@" in dts, "MSI routed through the GICv3 ITS"


def test_enumeration_config_space(rig):
    m, pci, br, _ = rig
    assert pci.r32(1, 0, 0, 0x00) == 0xFFFFFFFF, "bus 1 absent before the root port is configured"
    pci.setup_bridge()
    ids = pci.r32(1, 0, 0, 0x00)
    assert ids == (DEVICE_ID << 16) | VENDOR_ID
    cls = pci.r32(1, 0, 0, 0x08)
    assert cls >> 8 == 0x088000 and cls & 0xFF == 0x01, f"class/revision 0x{cls:08x}"
    # BAR0 sizing: write all-ones, read back the size mask
    pci.w32(1, 0, 0, 0x10, 0xFFFFFFFF)
    size_mask = pci.r32(1, 0, 0, 0x10)
    assert size_mask & 0xFFFFFFF0 == 0xFFFFF000, "BAR0 is 4 KiB"
    assert size_mask & 0xF == 0x0, "BAR0: 32-bit, non-prefetchable memory"
    assert pci.find_cap(1, 0, 0, 0x10), "PCI Express capability present"
    assert pci.find_cap(1, 0, 0, 0x05), "MSI capability present"
    exp = pci.find_cap(1, 0, 0, 0x10)
    port_type = (pci.r32(1, 0, 0, exp) >> 20) & 0xF
    assert port_type == 0, "Express Endpoint (behind a root port)"
    assert pci.r32(1, 0, 0, 0x3C) >> 8 & 0xFF == 1, "INTx pin A"


def test_mmio_reaches_rtl(rig):
    m, pci, br, _ = rig
    bar = pci.setup()
    dev = Device(m, bar)
    assert dev.rd("ID_VER") == ID_VER_VALUE
    for v in (0xDEADBEEF, 0x0, 0x12345678):
        dev.wr("SCRATCH", v)
        assert dev.rd("SCRATCH") == v
    # engine registers are gated until the bring-up sequence ran (RTL behaviour)
    assert dev.rd("STATUS") == 0xFFFFFFFF
    assert dev.rd("CLK_RST") & GATED
    dev.bringup()
    assert dev.rd("STATUS") & 0x1, "engine idle after bring-up"
    assert m.stat("stat-mmio-reads") > 0 and m.stat("stat-mmio-writes") > 0


def run_copy(m, dev, ring, src, dst, n, seed=1):
    import random
    rnd = random.Random(seed)
    data = bytes(rnd.getrandbits(8) for _ in range(n))
    m.write(src, data)
    dev.put_desc(ring, 0, src, dst, n)
    dev.ring(ring, 4)
    dev.wr("TAIL_PTR", 1)
    dev.wait("HEAD_PTR", 0xFFFFFFFF, 1)
    return data


def test_dma_guest_ram(rig):
    m, pci, br, _ = rig
    dev = Device(m, pci.setup())
    dev.bringup()
    ring, src, dst = 0x41000000, 0x41100000, 0x41200000
    data = run_copy(m, dev, ring, src, dst, 1024)
    assert m.read(dst, 1024) == data, "destination in guest RAM matches source"
    crc_field = int.from_bytes(m.read(ring + 0x18, 4), "little")
    flags = int.from_bytes(m.read(ring + 0x14, 4), "little")
    assert crc_field == crc32(data), "descriptor CRC matches zlib"
    assert dev.rd("CRC_RESULT") == crc32(data)
    assert flags == DFLAG_DONE | DFLAG_IOC, "descriptor handed back, OWN clear"
    # 6 fetch + 256 rd + 256 wr + 2 write-backs = 520 DMA operations, all through QEMU
    assert m.stat("stat-dma-reads") == 6 + 256
    assert m.stat("stat-dma-writes") == 256 + 2
    assert m.stat("stat-dma-errors") == 0


def test_dma_above_4g(rig):
    """With -m 5G, guest RAM extends past 4 GiB; the whole path must keep 64 bits."""
    m, pci, br, _ = rig
    dev = Device(m, pci.setup())
    dev.bringup()
    ring, src, dst = 0x140000000, 0x150000000, 0x15FFFFF00   # dst crosses 0x1_6000_0000
    data = run_copy(m, dev, ring, src, dst, 512, seed=7)
    assert m.read(dst, 512) == data
    assert int.from_bytes(m.read(ring + 0x18, 4), "little") == crc32(data)
    # nothing was written into the low 4 GiB alias of those addresses
    assert m.read(dst & 0xFFFFFFFF, 16) == bytes(16) or (dst & 0xFFFFFFFF) < 0x40000000


def test_msi_delivery(rig):
    """Point the MSI at plain guest RAM so the message write itself is observable."""
    m, pci, br, _ = rig
    dev = Device(m, pci.setup())
    msi_addr, msi_data = 0x40100000, 0xABCD
    m.writel(msi_addr, 0)
    pci.enable_msi(msi_addr, msi_data)
    dev.bringup()
    run_copy(m, dev, 0x41000000, 0x41100000, 0x41200000, 64)
    deadline = __import__("time").time() + 10
    while m.readl(msi_addr) != msi_data and __import__("time").time() < deadline:
        pass
    assert m.readl(msi_addr) == msi_data, "MSI message write landed in guest memory"
    assert m.stat("stat-msi") == 1
    assert dev.rd("IRQ_STATUS") == 1
    dev.wr("IRQ_STATUS", 1)
    assert dev.rd("IRQ_STATUS") == 0


def test_msi_disabled_suppressed(rig):
    m, pci, br, _ = rig
    dev = Device(m, pci.setup())
    dev.bringup()
    run_copy(m, dev, 0x41000000, 0x41100000, 0x41200000, 64)
    assert m.stat("stat-msi") == 0
    assert m.stat("stat-msi-suppressed") == 1, "RTL raised MSI, QEMU did not deliver it (MSI off)"


def test_bus_master_disabled(rig):
    """With Bus Master Enable cleared, QEMU's bus-master address space is off:
    the RTL's descriptor fetch gets a bus error (error code 4)."""
    m, pci, br, _ = rig
    dev = Device(m, pci.setup(bus_master=False))
    dev.bringup()
    dev.put_desc(0x41000000, 0, 0x41100000, 0x41200000, 64)
    dev.ring(0x41000000, 4)
    dev.wr("TAIL_PTR", 1)
    st = dev.wait("STATUS", 0x4, 0x4)                     # HALTED
    assert (st >> 8) & 0xF == 4, "BUS error code"
    assert m.stat("stat-dma-errors") >= 1
    assert dev.rd("IRQ_STATUS") == 0x2


def test_reset_propagates(rig):
    m, pci, br, _ = rig
    dev = Device(m, pci.setup())
    dev.bringup()
    dev.wr("SCRATCH", 0x5555AAAA)
    assert dev.rd("SCRATCH") == 0x5555AAAA
    m.qmp.cmd("system_reset")
    bar = pci.setup()                                     # config space was reset too
    dev = Device(m, bar)
    assert dev.rd("SCRATCH") == 0, "RTL saw the reset"
    assert dev.rd("CLK_RST") & CLK_EN == 0
    assert dev.rd("ID_VER") == ID_VER_VALUE


def test_simulator_loss_reads_all_ones(rig):
    m, pci, br, _ = rig
    dev = Device(m, pci.setup())
    assert dev.rd("ID_VER") == ID_VER_VALUE
    br.proc.terminate()
    br.proc.wait(10)
    assert dev.rd("ID_VER") == 0xFFFFFFFF, "dead endpoint reads all-ones, QEMU keeps running"
    dev.wr("SCRATCH", 1)                                  # must not hang or crash
    assert m.proc.poll() is None
