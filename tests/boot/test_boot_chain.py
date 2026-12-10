"""
Milestone 4: ARM64 boot chain. Each test boots the real guest and checks the
console for facts printed by the firmware and by the running kernel.
"""
import re

import pytest

from lib.guest import GuestRun

EXPECTED_ENTRY_EL = {"direct": "EL1", "uboot": "EL2", "tfa": "EL2"}


@pytest.mark.parametrize("mode", ["direct", "uboot", "tfa"])
def test_boot_mode(mode):
    g = GuestRun(mode, "boot_info", timeout=120)
    g.assert_ok()
    info = {}
    for line in g.text.splitlines():
        if line.startswith("BOOTINFO "):
            k, _, v = line[9:].partition("=")
            info[k] = v
    assert info["kernel"].startswith("6.18."), info["kernel"]
    assert info["cpus"] == "2", "secondary CPU brought up via PSCI"
    assert info["entry_el"] == EXPECTED_ENTRY_EL[mode]
    assert "GICv3" in info["gic"] and int(info["its"]) >= 1, "GICv3 with ITS"
    assert "PSCIv1" in info["psci"]
    for opt in ("PCI", "PCI_MSI", "PCI_HOST_GENERIC", "ARM_GIC_V3_ITS", "DEBUG_FS", "FTRACE",
                "FUNCTION_TRACER", "FUNCTION_GRAPH_TRACER", "TRACEPOINTS", "DMA_API_DEBUG",
                "MODULES"):
        assert info[f"config_{opt}"] == "y", opt
    # deliberately not needed (docs/ARCHITECTURE.md correction #10)
    assert info["config_DMADEVICES"] == "n" and info["config_DMA_ENGINE"] == "n"


def test_tfa_stage_order():
    """EL3 firmware stages run in order before U-Boot and Linux."""
    g = GuestRun("tfa", "boot_info", log_name="boot_tfa_order.log", timeout=120)
    g.assert_ok()
    marks = ["NOTICE:  BL1: Booting BL2", "NOTICE:  BL2: v", "NOTICE:  BL1: Booting BL31",
             "NOTICE:  BL31: v", "U-Boot 20", "Starting kernel", "started at EL2",
             "VSOC-AUTORUN-EXIT boot_info rc=0"]
    pos = [g.text.find(m) for m in marks]
    assert all(p >= 0 for p in pos), dict(zip(marks, pos))
    assert pos == sorted(pos), "boot stages out of order"


def test_lspci_enumeration():
    g = GuestRun("tfa", "lspci", timeout=120)
    g.assert_ok()
    t = g.text
    assert re.search(r"^01:00\.0 Class \[0880\]: Device \[1234:5643\] \(rev 01\)", t, re.M)
    assert "Region 0: Memory at" in t and "(32-bit, non-prefetchable) [size=4K]" in t
    assert re.search(r"Capabilities: \[\w+\] MSI: Enable\S Count=1/1 Maskable- 64bit\+", t)
    assert "Express (v2) Endpoint" in t
    assert "BusMaster" in t
    raw = dict(kv.split("=") for kv in re.search(r"^RAWCFG (.*)$", t, re.M).group(1).split())
    assert raw["vendor"] == "1234" and raw["device"] == "5643"
    assert raw["class"] == "0880" and raw["rev"] == "01"
    assert raw["pin"] == "01", "INTA (raw register; lspci 3.15.0 mislabels it as pin B)"
