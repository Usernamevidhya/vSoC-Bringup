"""rtl/vsoc_dma_pkg.vh and include/vsoc_regs.h must describe the same hardware."""
import os
import re

from lib.vsoc_env import ROOT

# Verilog macro -> C macro (C names drop the bit-position form for masks)
PAIRS = {
    "VSOC_ID_VER_VALUE": "VSOC_ID_VER_VALUE",
    "VSOC_FI_WRITABLE_MASK": "VSOC_FI_WRITABLE_MASK",
    "VSOC_DESC_SIZE": "VSOC_DESC_SIZE",
    "VSOC_MAX_XFER": "VSOC_MAX_XFER",
}


def verilog_defines():
    out = {}
    for name, val in re.findall(r"^`define\s+(\w+)\s+(\S+)", open(os.path.join(ROOT, "rtl", "vsoc_dma_pkg.vh")).read(), re.M):
        m = re.match(r"(\d+)'([hdb])([0-9a-fA-F_]+)", val)
        if m:
            out[name] = int(m.group(3).replace("_", ""), {"h": 16, "d": 10, "b": 2}[m.group(2)])
        elif val.isdigit():
            out[name] = int(val)
    return out


def c_defines():
    out = {}
    for name, val in re.findall(r"^#define\s+(\w+)\s+(.+?)(?:\s*/\*.*)?$", open(os.path.join(ROOT, "include", "vsoc_regs.h")).read(), re.M):
        val = val.strip()
        m = re.fullmatch(r"\(1u << (\d+)\)", val)
        if m:
            out[name] = ("bit", int(m.group(1)))
        elif re.fullmatch(r"0x[0-9a-fA-F]+u?|\d+u?", val):
            out[name] = int(val.rstrip("u"), 0)
    return out


def test_register_offsets_match():
    v, c = verilog_defines(), c_defines()
    regs = [k for k in v if k.startswith("VSOC_REG_")]
    assert len(regs) == 15
    for k in regs:
        assert c[k] == v[k], f"{k}: verilog 0x{v[k]:x} vs C 0x{c[k]:x}"


def test_bit_positions_match():
    v, c = verilog_defines(), c_defines()
    groups = [("VSOC_CLKRST_", "VSOC_CLKRST_"), ("VSOC_CTRL_", "VSOC_CTRL_"), ("VSOC_STATUS_", "VSOC_STATUS_"),
              ("VSOC_IRQ_", "VSOC_IRQ_"), ("VSOC_FI_", "VSOC_FI_"), ("VSOC_DFLAG_", "VSOC_DFLAG_")]
    checked = 0
    for vp, cp in groups:
        for k, pos in v.items():
            if k.startswith(vp) and k in c and isinstance(c[k], tuple):
                assert c[k][1] == pos, f"{k}: bit {pos} in Verilog, bit {c[k][1]} in C"
                checked += 1
    assert checked >= 20, checked


def test_constants_and_error_codes_match():
    v, c = verilog_defines(), c_defines()
    for k in PAIRS:
        assert c[PAIRS[k]] == v[k], k
    for k in [x for x in v if x.startswith("VSOC_ERR_")]:
        assert c[k] == v[k], k
    for k in ("SRC_LO", "SRC_HI", "DST_LO", "DST_HI", "LEN", "FLAGS", "CRC"):
        assert c["VSOC_DESC_" + k] == v["VSOC_DESC_" + k], k
