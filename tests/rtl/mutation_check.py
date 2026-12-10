#!/usr/bin/env python3
"""
Mutation check: does the RTL test suite actually detect bugs?

Each mutant is a copy of rtl/vsoc_dma_accel.v with one deliberate, realistic
bug. The Verilator testbench is rebuilt against the mutant and run. A mutant
is "killed" if at least one of the tests expected to catch it FAILS.
A surviving mutant means a hole in the test suite, and this script exits 1.

    python3 tests/rtl/mutation_check.py          # all mutants
    python3 tests/rtl/mutation_check.py -k crc   # mutants whose name contains 'crc'
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
RTL = os.path.join(ROOT, "rtl", "vsoc_dma_accel.v")

# (name, original text, mutated text, tests expected to catch it, what it models)
MUTANTS = [
    ("w1c_clear_wins",
     "(irq_status & ~irq_w1c) | irq_ev",
     "(irq_status | irq_ev) & ~irq_w1c",
     ["irq_set_wins"],
     "software clear beats a same-cycle hardware event (lost interrupt)"),
    ("no_msi_rearm",
     "msi_fire    = pend_nx & (~pend_cur | wr_irqst | unmask_wr)",
     "msi_fire    = pend_nx & (~pend_cur)",
     ["irq_set_wins", "irq_mask_w1c"],
     "MSI only on 0->1 of pending; no re-send on ack/unmask"),
    ("crc_poly",
     "32'hEDB8_8320",
     "32'hEDB8_8321",
     ["crc_vectors", "dma_single"],
     "wrong CRC polynomial"),
    ("addr_no_carry",
     "issue(1'b1, d_dst + {47'd0, off}, mem_rsp_rdata);",
     "issue(1'b1, {d_dst[63:32], d_dst[31:0] + {15'd0, off}}, mem_rsp_rdata);",
     ["dma_64bit"],
     "destination address computed in 32 bits (no carry into the high word)"),
    ("gated_read_leaks",
     "gated_hit ? 32'hFFFF_FFFF : rd_mux",
     "rd_mux",
     ["gated_access", "reset_values"],
     "gated register read returns live data instead of all-ones"),
    ("no_own_check",
     "if (!d_flags[`VSOC_DFLAG_OWN]) begin",
     "if (1'b0) begin",
     ["desc_not_owned"],
     "engine processes descriptors software never handed over"),
    ("no_drain",
     "                if (waiting) begin\n                    state <= S_DRAIN;",
     "                if (1'b0) begin\n                    state <= S_DRAIN;",
     ["watchdog"],
     "watchdog abort leaves a response outstanding (stale data on next transfer)"),
    ("valid_held_after_accept",
     "            if (acc) begin\n                mreq_valid <= 1'b0;\n                waiting    <= 1'b1;",
     "            if (acc) begin\n                waiting    <= 1'b1;",
     ["dma_single"],
     "request stays valid after acceptance (caught by the one-outstanding assertion)"),
    ("ring_cfg_unlocked",
     "`VSOC_REG_RING_LEN: if (!ctrl_run) begin",
     "`VSOC_REG_RING_LEN: begin",
     ["ring_cfg_lock"],
     "ring length can change while the engine runs"),
]


def build_and_run(mutant_src, workdir, tests):
    rtl_dir = os.path.join(workdir, "rtl")
    os.makedirs(rtl_dir)
    shutil.copy(os.path.join(ROOT, "rtl", "vsoc_dma_pkg.vh"), rtl_dir)
    with open(os.path.join(rtl_dir, "vsoc_dma_accel.v"), "w") as f:
        f.write(mutant_src)
    obj = os.path.join(workdir, "obj")
    cmd = ["verilator", "--cc", "--exe", "--build", "-j", "2", "--trace",
           "-Wno-fatal", "-Wno-lint", "-Wno-style", "-I" + rtl_dir,
           "--top-module", "vsoc_dma_accel", "-O2", "-DVSOC_ASSERTIONS", "--Mdir", obj,
           "-CFLAGS", f"-O2 -std=c++17 -I{ROOT}/include -I{ROOT}/sim",
           "-LDFLAGS", "-lz", "-o", "vsoc_sim",
           os.path.join(rtl_dir, "vsoc_dma_accel.v"), os.path.join(ROOT, "sim", "main.cpp")]
    b = subprocess.run(cmd, capture_output=True, text=True)
    if b.returncode != 0:
        return None, "build failed:\n" + b.stderr[-2000:]
    r = subprocess.run([os.path.join(obj, "vsoc_sim"), "--no-vcd"] + tests,
                       capture_output=True, text=True, cwd=workdir, timeout=600)
    results = dict(re.findall(r"^TEST (\S+) (PASS|FAIL)", r.stdout, re.M))
    # a test that never reported (simulation stopped by an assertion) is a failure
    for t in tests:
        if t not in results:
            results[t] = "FAIL"
    if "ASSERTION FAILED" in r.stdout:
        results["(assertion)"] = "FAIL"
    return results, r.stdout


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-k", default="")
    args = ap.parse_args()
    src = open(RTL).read()
    survived = 0
    ran = 0
    for name, old, new, tests, why in MUTANTS:
        if args.k not in name:
            continue
        ran += 1
        if src.count(old) != 1:
            print(f"MUTANT {name}: ERROR pattern found {src.count(old)} times (RTL changed?)")
            survived += 1
            continue
        with tempfile.TemporaryDirectory() as d:
            results, log = build_and_run(src.replace(old, new), d, tests)
        if results is None:
            print(f"MUTANT {name}: ERROR {log}")
            survived += 1
            continue
        failed = [t for t, v in results.items() if v == "FAIL"]
        if failed:
            print(f"MUTANT {name}: KILLED by {', '.join(failed)}   [{why}]")
        else:
            print(f"MUTANT {name}: SURVIVED  [{why}] -- test suite hole")
            survived += 1
    print(f"MUTATION SUMMARY killed={ran - survived}/{ran}")
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
