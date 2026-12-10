"""
Milestones 5-7: the Linux driver and user-space tool inside the booted guest
(TF-A -> U-Boot -> Linux, device backed by the Verilator RTL). Each guest
script prints 'CHECK <name> PASS|FAIL'; every check is a pytest case.
"""
import re

import pytest

from lib.guest import GuestRun

DRIVER_CHECKS = ["insmod", "devnode", "bound", "msi_enabled", "info", "registers", "dma_random",
                 "dma_max", "dma_min", "batch", "irq_poll", "ring_mmap", "debugfs_regs", "fault_crc",
                 "fault_delay", "fault_stall", "fault_clkgate", "fault_dropirq", "rpm_suspended",
                 "rpm_resume_xfer", "rpm_counts", "stats", "bad_len", "dma_api_clean", "rmmod",
                 "devnode_gone", "reinsmod", "dma_after_reload"]
INTX_CHECKS = ["insmod", "intx_mode", "msi_disabled", "dma", "batch", "irq_poll"]
_runs = {}


def guest(script):
    if script not in _runs:
        g = GuestRun("tfa", script, timeout=300)
        _runs[script] = (g, dict(re.findall(r"^CHECK (\S+) (PASS|FAIL)", g.text, re.M)))
    g, res = _runs[script]
    # the guest script itself must have run to its end in this session
    assert f"VSOC-AUTORUN-BEGIN {script}" in g.text, f"guest run did not happen (rc={g.rc}); see {g.log}"
    return g, res


@pytest.mark.parametrize("check", DRIVER_CHECKS)
def test_driver(check):
    g, res = guest("driver")
    assert res.get(check) == "PASS", re.findall(rf"=== {check}:.*?CHECK {check} \w+", g.text, re.S)


@pytest.mark.parametrize("check", INTX_CHECKS)
def test_driver_intx(check):
    g, res = guest("driver_intx")
    assert res.get(check) == "PASS", g.text[-3000:]


def test_driver_reports_exception_level():
    g, _ = guest("driver")
    assert "kernel executing at EL1 (CurrentEL)" in g.text


def test_no_kernel_warnings_in_normal_operation():
    g, _ = guest("driver")
    for bad in ("WARNING:", "BUG:", "Oops", "Call trace", "DMA-API: vsoc"):
        assert bad not in g.text, bad


def test_tracepoints_and_function_graph():
    g = GuestRun("tfa", "trace", timeout=200)
    g.assert_ok()
    m = re.search(r"TRACE submits=(\d+) completes=(\d+)", g.text)
    assert m and int(m.group(1)) >= 4 and int(m.group(2)) >= 4
    assert "vsoc_hardirq [vsoc_pcie]() {" in g.text
