"""
Shared test infrastructure: paths, process management, the QEMU qtest and
QMP clients, and a minimal PCI enumerator for qtest-driven device tests.

Nothing here decides PASS/FAIL; tests assert on values read back from the
device, guest memory or logs.
"""
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import tempfile
import time
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
QEMU = os.path.join(ROOT, "qemu", "src", "build", "qemu-system-aarch64")
BRIDGE = os.path.join(ROOT, "sim", "build", "vsoc_bridge")
SIM = os.path.join(ROOT, "sim", "build", "vsoc_sim")
LOGS = os.path.join(ROOT, "logs")

# register map (kept in sync with include/vsoc_regs.h by test_header_sync)
REG = dict(ID_VER=0x00, CLK_RST=0x04, CTRL=0x08, STATUS=0x0C, IRQ_STATUS=0x10,
           IRQ_MASK=0x14, RING_BASE_LO=0x18, RING_BASE_HI=0x1C, RING_LEN=0x20,
           TAIL_PTR=0x24, HEAD_PTR=0x28, CRC_RESULT=0x2C, FAULT_INJ=0x30,
           SCRATCH=0x34, DONE_COUNT=0x38)
ID_VER_VALUE = 0x56430100
VENDOR_ID, DEVICE_ID = 0x1234, 0x5643
CLK_EN, SOFT_RST, PLL_LOCK, RST_DONE, GATED = 1 << 0, 1 << 1, 1 << 8, 1 << 9, 1 << 16
DFLAG_OWN, DFLAG_IOC, DFLAG_DONE = 1, 2, 4

# QEMU virt machine (confirmed from the generated DTB in test_dtb_layout)
ECAM_BASE = 0x4010000000
MMIO32_BASE = 0x10000000


def crc32(b: bytes) -> int:
    return zlib.crc32(b) & 0xFFFFFFFF


def require(path, hint):
    if not os.path.exists(path):
        raise FileNotFoundError(f"{path} missing - {hint}")


class Bridge:
    """The Verilator co-simulation server as a child process."""

    def __init__(self, workdir, vcd=None, log=None):
        require(BRIDGE, "run: make -C sim bridge")
        self.sock = os.path.join(workdir, "vsoc.sock")
        cmd = [BRIDGE, "--socket", self.sock]
        if vcd:
            cmd += ["--vcd", vcd, "--vcd-cycles", "400000"]
        if log:
            cmd += ["--log", log]
        self.out_path = os.path.join(workdir, "bridge.out")
        self.out = open(self.out_path, "w")
        self.proc = subprocess.Popen(cmd, stdout=self.out, stderr=subprocess.STDOUT)
        deadline = time.time() + 10
        while not os.path.exists(self.sock):
            if self.proc.poll() is not None or time.time() > deadline:
                raise RuntimeError("bridge did not start: " + open(self.out_path).read())
            time.sleep(0.02)

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.out.close()
        return open(self.out_path).read()

    def stats(self):
        text = open(self.out_path).read()
        m = re.search(r"stats (.*)", text)
        return dict(kv.split("=") for kv in m.group(1).split()) if m else {}


class Qmp:
    def __init__(self, path, timeout=10):
        deadline = time.time() + timeout
        while True:
            try:
                self.s = socket.socket(socket.AF_UNIX)
                self.s.connect(path)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.05)
        self.f = self.s.makefile("rw")
        json.loads(self.f.readline())          # greeting
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        msg = {"execute": name}
        if args:
            msg["arguments"] = args
        self.f.write(json.dumps(msg) + "\n")
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "return" in r:
                return r["return"]
            if "error" in r:
                raise RuntimeError(r["error"])
            # asynchronous events are ignored

    def close(self):
        self.s.close()


class QtestMachine:
    """QEMU virt machine under the qtest accelerator: no guest CPU runs; the
    test reads and writes guest-physical addresses directly."""

    def __init__(self, workdir, bridge_sock, mem="5G", extra=None, trace=False):
        require(QEMU, "run: scripts/build_qemu.sh")
        self.workdir = workdir
        qt_path = os.path.join(workdir, "qtest.sock")
        self.qmp_path = os.path.join(workdir, "qmp.sock")
        ls = socket.socket(socket.AF_UNIX)
        ls.bind(qt_path)
        ls.listen(1)
        cmd = [QEMU, "-M", "virt,gic-version=3", "-cpu", "cortex-a57", "-m", mem,
               "-accel", "qtest", "-qtest", "unix:" + qt_path,
               "-qmp", f"unix:{self.qmp_path},server=on,wait=off",
               "-display", "none", "-nic", "none", "-serial", "none", "-monitor", "none",
               "-device", "pcie-root-port,id=rp0,chassis=1,addr=1.0",
               "-device", f"vsoc-pci,id=vsoc0,bus=rp0,socket={bridge_sock}"]
        if trace:
            cmd += ["-trace", "vsoc_*"]
        cmd += extra or []
        self.err_path = os.path.join(workdir, "qemu.err")
        self.err = open(self.err_path, "w")
        self.proc = subprocess.Popen(cmd, stdout=self.err, stderr=subprocess.STDOUT)
        ls.settimeout(20)
        self.conn, _ = ls.accept()
        ls.close()
        self.f = self.conn.makefile("rw")
        self.qmp = Qmp(self.qmp_path)

    # --- qtest primitives
    def _cmd(self, line):
        self.f.write(line + "\n")
        self.f.flush()
        while True:
            r = self.f.readline()
            if not r:
                raise RuntimeError("qtest connection closed; qemu log:\n" + open(self.err_path).read())
            if r.startswith("IRQ"):
                continue
            if not r.startswith("OK"):
                raise RuntimeError(f"qtest '{line}' -> {r.strip()}")
            return r.strip()

    def readl(self, a):
        return int(self._cmd(f"readl 0x{a:x}").split()[1], 16)

    def writel(self, a, v):
        self._cmd(f"writel 0x{a:x} 0x{v & 0xFFFFFFFF:x}")

    def write(self, a, data: bytes):
        self._cmd(f"write 0x{a:x} {len(data)} 0x{data.hex()}")

    def read(self, a, n) -> bytes:
        return bytes.fromhex(self._cmd(f"read 0x{a:x} {n}").split()[1][2:])

    def stat(self, name):
        return self.qmp.cmd("qom-get", path="/machine/peripheral/vsoc0", property=name)

    def close(self):
        try:
            self.qmp.cmd("quit")
        except Exception:
            pass
        try:
            self.proc.wait(10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self.err.close()
        return open(self.err_path).read()


class PciEcam:
    """Just enough PCI configuration to reach the device without firmware:
    program the root port's bus numbers and memory window, then the
    endpoint's BAR0 and command register."""

    def __init__(self, m: QtestMachine):
        self.m = m

    @staticmethod
    def addr(bus, dev, fn, off):
        return ECAM_BASE + (bus << 20) + (dev << 15) + (fn << 12) + off

    def r32(self, b, d, f, o):
        return self.m.readl(self.addr(b, d, f, o))

    def w32(self, b, d, f, o, v):
        self.m.writel(self.addr(b, d, f, o), v)

    def find_cap(self, b, d, f, cap_id):
        if not (self.r32(b, d, f, 0x04) >> 16) & 0x10:      # status.CAP_LIST
            return None
        p = self.r32(b, d, f, 0x34) & 0xFC
        while p:
            v = self.r32(b, d, f, p)
            if v & 0xFF == cap_id:
                return p
            p = (v >> 8) & 0xFC
        return None

    def setup_bridge(self, bar=MMIO32_BASE):
        # Root port 00:01.0: bus 1 only exists once the bridge has a secondary
        # bus number; until then config reads to bus 1 return all-ones.
        self.w32(0, 1, 0, 0x18, (1 << 16) | (1 << 8) | 0)    # sub=1 sec=1 pri=0
        mb = (bar >> 16) & 0xFFF0
        self.w32(0, 1, 0, 0x20, (mb << 16) | mb)             # forward [bar, bar+1MiB)
        self.w32(0, 1, 0, 0x04, 0x6)                         # MEM | BUS_MASTER

    def setup(self, bar=MMIO32_BASE, bus_master=True):
        self.setup_bridge(bar)
        self.w32(1, 0, 0, 0x10, bar)                         # endpoint BAR0
        self.set_command(mem=True, bus_master=bus_master)
        return bar

    def set_command(self, mem=True, bus_master=True):
        self.w32(1, 0, 0, 0x04, (2 if mem else 0) | (4 if bus_master else 0))

    def enable_msi(self, addr, data):
        p = self.find_cap(1, 0, 0, 0x05)
        assert p, "MSI capability not found"
        ctrl = self.r32(1, 0, 0, p) >> 16
        assert ctrl & 0x80, "MSI should be 64-bit capable"
        self.w32(1, 0, 0, p + 4, addr & 0xFFFFFFFF)
        self.w32(1, 0, 0, p + 8, addr >> 32)
        self.w32(1, 0, 0, p + 12, data)
        self.w32(1, 0, 0, p, ((ctrl | 1) << 16) | (self.r32(1, 0, 0, p) & 0xFFFF))
        return p


class Device:
    """Register-level driver of the device through BAR0 (qtest)."""

    def __init__(self, m: QtestMachine, bar):
        self.m, self.bar = m, bar

    def rd(self, name):
        return self.m.readl(self.bar + REG[name])

    def wr(self, name, v):
        self.m.writel(self.bar + REG[name], v)

    def wait(self, name, mask, val, timeout=20.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            v = self.rd(name)
            if v & mask == val:
                return v
        raise TimeoutError(f"{name} & 0x{mask:x} never became 0x{val:x} (last 0x{v:08x})")

    def bringup(self):
        self.wr("CLK_RST", CLK_EN)
        self.wait("CLK_RST", PLL_LOCK, PLL_LOCK)
        self.wr("CLK_RST", CLK_EN | SOFT_RST)
        self.wait("CLK_RST", RST_DONE, RST_DONE)

    def ring(self, base, length, irq_mask=0):
        self.wr("CTRL", 0)
        self.wr("RING_BASE_LO", base & 0xFFFFFFFF)
        self.wr("RING_BASE_HI", base >> 32)
        self.wr("RING_LEN", length)
        self.wr("IRQ_MASK", irq_mask)
        self.wr("CTRL", 1)

    def put_desc(self, ring, idx, src, dst, length, flags=DFLAG_OWN | DFLAG_IOC):
        d = ring + idx * 32
        body = (src.to_bytes(8, "little") + dst.to_bytes(8, "little") +
                length.to_bytes(4, "little") + (0).to_bytes(4, "little") + bytes(8))
        self.m.write(d, body)
        self.m.writel(d + 0x14, flags)        # ownership last


def tmpdir(prefix):
    return tempfile.mkdtemp(prefix=prefix, dir="/tmp")


def cleanup(d):
    shutil.rmtree(d, ignore_errors=True)
