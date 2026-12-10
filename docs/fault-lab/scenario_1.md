# Fault Lab — Scenario 1: Clock-gated MMIO access

Two related bugs, both "the driver touched the engine without a guarantee
that its clock was running":

* **1a — bring-up sequencing** (`fault_lab=1`): the driver requests the
  engine soft reset immediately after enabling the clock, without waiting
  for `PLL_LOCK`.
* **1b — runtime PM** (`fault_lab=4`): a register dump path accesses
  engine registers without holding a runtime-PM reference, while
  autosuspend has gated the clock.

Reproduce:

```bash
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=1a vsoc.fl=1" \
    --bridge-log logs/faultlab/s1a_bug_bridge.log --vcd waveforms/curated/s1a_bug.vcd.gz
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=1a vsoc.fl=0"   # fixed
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=1b vsoc.fl=4"   # 1b faulty
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=1b vsoc.fl=0"   # 1b fixed
python3 -m pytest tests/faultlab -k s1                                            # regression
```

> **Simulated vs. real.** On real silicon, an access to an unclocked
> block often hangs the interconnect or raises an SError. Here the RTL
> returns all-ones and drops the write, which is what a PCIe read to a
> non-responding function looks like. The *software* mistake and its
> fix are the same in both worlds; the symptom here is the gentler one.

---

## 1a — Reset requested before the clock is stable

### 1. Initial system state
Fresh boot through TF-A → U-Boot → Linux. The QEMU PCI reset has
propagated to the RTL (`RESET` at cycle 5 in the bridge log):
`CLK_RST = 0x00000000`, engine domain in reset, `RST_DONE = 0`.
Co-simulation PLL settle time: 64 cycles (`-GPLL_LOCK_CYCLES=64`), advancing
with bus activity (see §7 for why).

### 2. Fault injection method
`insmod vsoc_pcie.ko fault_lab=1` selects this code in `vsoc_hw_bringup()`
(and the same shortcut in `vsoc_runtime_resume()`):

```c
wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN);
/* FAULT LAB 1 (wrong): request reset before the clock is stable */
wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST);
return 0;
```

The ring-programming read-back check is skipped too, as a driver that
"knows" the hardware is ready would.

### 3. Expected behaviour (of a correct system)
Probe brings the engine out of reset, programs the ring and starts it.
`vsoc_test registers` shows valid engine registers; a DMA transfer
completes.

### 4. Actual observed behaviour
Probe "succeeds" — nothing checks that the device came up:

```
FL insmod_rc=0
  0x04 CLK_RST       0x00010001  CLK_EN=1 PLL_LOCK=0 RST_DONE=0 GATED_ACCESS=1
  0x0c STATUS        0xffffffff  <all-ones: engine not clocked>
ERROR: engine registers read all-ones (clock gated / not ready)
FL registers_rc=1
vsoc_pcie 0000:01:00.0: recovery (request timeout): 1 descriptor(s) outstanding, HEAD=4294967295 STATUS=0xffffffff IRQ_STATUS=0x0
vsoc_pcie 0000:01:00.0: engine not idle after stop (STATUS=0xffffffff); device disabled
vsoc_pcie 0000:01:00.0: leaking 2 x 64 bytes of DMA buffers owned by an unresponsive device
ioctl XFER: Input/output error
```

The engine was never reset (`RST_DONE=0`), so every engine-domain
register access is rejected and the sticky `GATED_ACCESS` flag is set.
Whether `PLL_LOCK` happens to read 1 at the moment of the dump depends on
how many accesses occurred since the last clock enable; `RST_DONE=0` does
not: the faulty driver always requests the reset before the lock.

### 5. Relevant logs
RTL-side transaction log (`logs/faultlab/evidence/s1a_bug_bridge.log`, cycle-stamped):

```
[        11] MMIO W CLK_RST      (0x004) <- 0x00000001     CLK_EN
[        12] MMIO W CLK_RST      (0x004) <- 0x00000003     SOFT_RST, one access later
[        13] MMIO W CTRL         (0x008) <- 0x00000000     ring programming ...
[        16] MMIO W RING_LEN     (0x020) <- 0x00000040
[        19] MMIO W CTRL         (0x008) <- 0xffff0003     RUN | WDOG_EN
[        22] MMIO R CTRL         (0x008) -> 0xffffffff     ... all rejected
[        28] MMIO R RING_LEN     (0x020) -> 0xffffffff
```

Fixed driver (`evidence/s1a_fix_bridge.log`): `CLK_EN` @11, `CLK_RST`
polled (`0x001` @13, …) until `0x101` (PLL_LOCK) @77, then `SOFT_RST`,
`0x301` (RST_DONE) @87, then ring programming.

### 6. Waveform observations
![1a faulty](../img/s1a_bug.png)

`clk_en_r` rises at cycle 11; the `SOFT_RST` write at cycle 12 arrives
while `pll_lock` is still 0. The RTL accepts a soft reset only while the
engine clock runs (`eng_ce`), so `rst_done` never rises and `eng_ok` stays
0. The ring writes that follow (13–19) are rejected and `gated_access`
latches.

![1a fixed](../img/s1a_fix.png)

### 7. Root-cause analysis
A clock-enable is a *request*. The PLL (and the clock tree behind it)
needs time to settle, and the hardware reports completion in `PLL_LOCK`.
A synchronous reset only takes effect on clock edges, so a reset issued
before the clock runs is lost. The driver also had no way to notice:
it never read anything back.

**Why this bug was hard to reproduce in co-simulation** (the most
instructive part of the scenario):

| Time model | Result |
|---|---|
| bridge free-runs the RTL clock; PLL lock 16 cycles | bug never visible: the PLL locked long before the driver's next write |
| free-running; PLL lock 4096 cycles | bug visible in 3 of 5 runs: in the other two the simulator raced through 4096 cycles before the next write arrived (`SOFT_RST` landed at cycle 4108, after the lock). Measured during development; those logs were not kept |
| PLL advances with bus activity; 64 cycles | bug visible in 6 of 6 runs, `SOFT_RST` always at cycle 12 (`evidence/s1a_repeatability_64cycles.txt`) |

The guest and the RTL share no time base. A simulator that runs freely
while the guest is between two register writes advances by an amount
that depends on host load. Timing bugs then appear and disappear at
random. The final model makes the always-on sequencers advance with bus
activity (the PLL counter is excluded from the RTL's simulation-only
`busy` hint), so "touched the block N accesses too early" is
deterministic. The cost: a driver that waits with a plain sleep and no
register polling would never see the PLL lock here, while real hardware
would lock during the sleep. The driver polls, as drivers should.

### 8. Software correction
`vsoc_hw_bringup()` and `vsoc_runtime_resume()`:

```c
wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN);
ret = readl_poll_timeout(vd->regs + VSOC_REG_CLK_RST, v, v & VSOC_CLKRST_PLL_LOCK, 10, 100000);
...
wr(vd, VSOC_REG_CLK_RST, VSOC_CLKRST_CLK_EN | VSOC_CLKRST_SOFT_RST | VSOC_CLKRST_GATED);
ret = readl_poll_timeout(vd->regs + VSOC_REG_CLK_RST, v, v & VSOC_CLKRST_RST_DONE, 10, 100000);
```

plus a read-back of `RING_LEN` after programming, which turns a silent
failure into a probe error ("ring programming did not stick").

A second bug surfaced here, in the *correct* driver. When recovery could
not prove the engine idle, the process waiting for the DMA hung forever
in `wait_for_completion()`. Recovery now wakes every waiter with `-EIO`
and marks their buffers to be **leaked**: freeing memory that a
non-responding DMA engine might still write would trade a hang for silent
memory corruption.

### 9. Hardware correction
None required; the hardware behaved as specified. Two hardware features
made the diagnosis quick and are worth keeping: the sticky
`GATED_ACCESS` bit, and the always-on placement of `CLK_RST` (readable
while the engine is unusable). A designer could also make the RTL
*remember* a soft-reset request issued before lock and apply it once the
clock runs. That trades a simpler driver for hiding a software mistake.

### 10. Regression test
`tests/faultlab/test_faultlab.py`:

* `test_s1a_reset_before_pll_lock_fails` — faulty driver must show
  `RST_DONE=0` and `GATED_ACCESS=1` in `CLK_RST`, all-ones registers,
  `-EIO`, and the buffer leak.
* `test_s1a_correct_sequencing_works` — correct driver: `CLK_RST=0x301`,
  registers valid, DMA verified.

---

## 1b — Register dump while runtime PM has gated the clock

### 1. Initial system state
Driver loaded, one DMA transfer completed, device idle. Runtime PM
autosuspend (50 ms) then gates the engine clock: `runtime_status=suspended`,
`CLK_RST=0x00000200` (clock off, state retained, `RST_DONE=1`).

### 2. Fault injection method
`fault_lab=4` makes `vsoc_read_regs()` (used by `VSOC_IOC_REGS` and
`debugfs/vsoc0/regs`) skip `pm_runtime_resume_and_get()`.

### 3. Expected behaviour
A register dump shows the live engine state regardless of power state.

### 4. Actual observed behaviour
```
FL runtime_status=suspended
  0x04 CLK_RST       0x00010200  CLK_EN=0 PLL_LOCK=0 RST_DONE=1 GATED_ACCESS=1
  0x0c STATUS        0xffffffff  <all-ones: engine not clocked>
FL registers_rc=1
FL gated_accesses=1
```

### 5. Relevant logs — kernel trace
Faulty (`logs/faultlab/evidence/s1b_bug.log`):
```
vsoc_test-59   0.773334: vsoc_rpm: resume(clock on) clk_rst=0x00000301
vsoc_test-59   0.775019: vsoc_submit: slot=0 seq=1 len=64 doorbell_tail=1
irq/16-vsoc    0.777519: vsoc_complete: slot=0 seq=1 hw_err=0 crc=0xf3039afa latency_ns=1678560
kworker/0:0-8  0.842530: vsoc_rpm: suspend(clock gated) clk_rst=0x00000200
                         <- register dump happens here, no resume
```
Fixed (`evidence/s1b_fix.log`): the dump is preceded by
`vsoc_test-64 1.102849: vsoc_rpm: resume(clock on) clk_rst=0x00000301`.

### 6. Waveform observations
The RTL-side logs show the difference cycle by cycle. In both runs
autosuspend gates the clock at cycle 250 (`CLK_RST <- 0`).

Faulty (`evidence/s1b_bug_bridge.log`): the dump starts immediately.
```
[       250] MMIO W CLK_RST      (0x004) <- 0x00000000     autosuspend: clock gated
[       253] MMIO R ID_VER       (0x000) -> 0x56430100     always-on: fine
[       254] MMIO R CTRL         (0x008) -> 0xffffffff     engine: gated
[       255] MMIO R STATUS       (0x00c) -> 0xffffffff
```
Fixed (`evidence/s1b_fix_bridge.log`): runtime resume first.
```
[       250] MMIO W CLK_RST      (0x004) <- 0x00000000     autosuspend: clock gated
[       252] MMIO W CLK_RST      (0x004) <- 0x00000001     pm_runtime_resume_and_get(): CLK_EN
[       254] MMIO R CLK_RST      (0x004) -> 0x00000201     polling, not locked yet
[       318] MMIO R CLK_RST      (0x004) -> 0x00000301     PLL_LOCK after 64 polls
[       320] MMIO R CTRL         (0x008) -> 0xffff0003     engine: valid
[       321] MMIO R STATUS       (0x00c) -> 0x00000009
```

### 7. Root-cause analysis
Runtime PM makes "the clock is on" a *reference-counted* state. A
code path that does not hold a reference sees whatever the power state
happens to be. It works when the device was used recently and fails
after the autosuspend delay. This is a classic intermittent bug: it
depends on timing between unrelated users of the device.

### 8. Software correction
```c
ret = pm_runtime_resume_and_get(vd->dev);    /* clock on, reference held */
if (ret)
        return ret;
vsoc_snapshot_regs(vd, r);
pm_runtime_put_autosuspend(vd->dev);         /* may gate again after 50 ms */
```
Every engine access in the driver is now inside such a pair (submission
holds one until completion). The interrupt handler needs none, because
`IRQ_STATUS` is in the always-on domain.

### 9. Hardware correction
None. The always-on/engine split is what makes the bug *detectable*
rather than fatal.

### 10. Regression test
`test_s1b_dump_without_pm_reference_reads_gated`,
`test_s1b_dump_with_pm_reference_ok` (the latter asserts the dump caused a
second `resume(clock on)` trace event).
