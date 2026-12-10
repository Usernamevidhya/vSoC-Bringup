"""
Milestone 8: fault lab regression tests. Each scenario boots the full stack
(TF-A -> U-Boot -> Linux, QEMU + Verilator RTL) twice: once with the
deliberately wrong driver path (fault_lab=N) and once with the correct one.
The faulty run must show the documented symptom; the correct run must not.
Reports: docs/fault-lab/scenario_{1,2,3}.md
"""
import re

from lib.guest import GuestRun


def fl(g):
    out = {}
    for line in g.text.splitlines():
        if line.startswith("FL "):
            for k, v in re.findall(r"(\w+)=(\S+)", line):
                out[k] = v
    return out


def run(case, fault, extra="", tag="", timeout=300):
    g = GuestRun("tfa", "faultlab", log_name=f"faultlab/pytest_s{case}_{tag or fault}.log",
                 append=f"vsoc.case={case} vsoc.fl={fault} {extra}", timeout=timeout)
    g.assert_ok()
    return g, fl(g)


# ---------------------------------------------------------------- scenario 1a
def test_s1a_reset_before_pll_lock_fails():
    g, r = run("1a", 1)
    assert r["registers_rc"] == "1", "engine registers must read all-ones"
    clk_rst = int(r["clk_rst_line"].rsplit("_", 1)[1], 16)
    assert not clk_rst & (1 << 9), "RST_DONE must stay 0: the reset request preceded PLL lock"
    assert clk_rst & (1 << 16), "GATED_ACCESS set by the rejected engine accesses"
    assert r["dma_rc"] == "1"
    assert "engine not idle after stop" in g.text
    assert "leaking 2 x 64 bytes of DMA buffers" in g.text, "buffers leaked, not freed"


def test_s1a_correct_sequencing_works():
    g, r = run("1a", 0)
    assert r["registers_rc"] == "0" and r["dma_rc"] == "0"
    assert r["clk_rst_line"].endswith("0x00000301"), "CLK_EN, PLL_LOCK, RST_DONE"


# ---------------------------------------------------------------- scenario 1b
def test_s1b_dump_without_pm_reference_reads_gated():
    g, r = run("1b", 4)
    assert r["runtime_status"] == "suspended"
    assert r["registers_rc"] == "1"
    assert r["gated_accesses"] == "1"
    assert "0x00010200  CLK_EN=0 PLL_LOCK=0 RST_DONE=1 GATED_ACCESS=1" in g.text


def test_s1b_dump_with_pm_reference_ok():
    g, r = run("1b", 0)
    assert r["runtime_status"] == "suspended", "device was suspended before the dump"
    assert r["registers_rc"] == "0" and r["gated_accesses"] == "0"
    assert g.text.count("vsoc_rpm: resume(clock on)") >= 2, "dump resumed the clock"


# ---------------------------------------------------------------- scenario 2
def test_s2_wrong_sync_latent_on_coherent_platform():
    """Data looks right without bounce buffers, but DMA-API debug flags it."""
    g, r = run("2", 2, tag="bug_coherent")
    assert r["dma_rc"] == "0", "bug is invisible in the data on a coherent path"
    assert int(r["dma_api_errors_after"]) > 0
    assert "syncs DMA memory with different direction" in g.text
    assert "[mapped with DMA_FROM_DEVICE] [synced with DMA_TO_DEVICE]" in g.text


def test_s2_wrong_sync_corrupts_with_swiotlb():
    g, r = run("2", 2, "swiotlb=force", tag="bug_swiotlb")
    assert r["dma_rc"] == "1"
    assert "received 0xa5" in g.text, "CPU read the poisoned original, not the device's data"
    assert "sw_crc=0x4a9d36c6" in g.text, "crc32 of 4096 x 0xA5"


def test_s2_correct_ownership_with_swiotlb():
    g, r = run("2", 0, "swiotlb=force", tag="fix_swiotlb")
    assert r["dma_rc"] == "0"
    assert r["dma_api_errors_after"] == "0"


# ---------------------------------------------------------------- scenario 3
RUNS = 20


def test_s3_ack_after_processing_loses_completions():
    g, r = run("3", 3, f"vsoc.work=300 vsoc.runs={RUNS}", timeout=600)
    assert int(r["batches"]) == RUNS
    assert int(r["batches_with_lost_completion"]) >= 1, "race did not trigger in %d bursts" % RUNS
    assert int(r["recoveries"]) >= 1


def test_s3_ack_first_and_drain_loses_nothing():
    g, r = run("3", 0, f"vsoc.work=300 vsoc.runs={RUNS}", timeout=600)
    assert int(r["batches"]) == RUNS
    assert r["batches_with_lost_completion"] == "0"
    assert r["recoveries"] == "0" and r["timeouts"] == "0"
