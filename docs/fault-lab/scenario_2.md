# Fault Lab — Scenario 2: DMA data coherency failure

**Bug:** after a device-to-memory transfer, the driver "syncs the buffer
for the CPU" with the wrong DMA direction, then reads it while it is
still mapped (`fault_lab=2`).

Reproduce:

```bash
# faulty driver, normal (coherent, no bounce buffers) path
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=2 vsoc.fl=2"
# faulty driver, every streaming mapping bounced through swiotlb
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=2 vsoc.fl=2 swiotlb=force"
# correct driver, bounced
scripts/run_qemu.sh --mode tfa --run faultlab --append "vsoc.case=2 vsoc.fl=0 swiotlb=force"
python3 -m pytest tests/faultlab -k s2
```

> **Simulated vs. real.** QEMU models DMA as cache-coherent, so a missing
> cache flush or invalidate can never corrupt data here. What *is* real is
> Linux's swiotlb bounce buffering, used on actual systems for devices with
> limited addressing and for confidential-computing guests. `swiotlb=force`
> makes every streaming mapping go through a bounce buffer. An ownership
> mistake then loses data exactly as it would on a non-coherent SoC, for a
> different underlying reason. Both are cases of reading memory you do not
> own.

### 1. Initial system state
Driver loaded; `CONFIG_DMA_API_DEBUG=y` (`error_count = 0`).
With `swiotlb=force`: `software IO TLB: mapped [mem 0x7eb00000-0x7ec00000] (1MB)`.

### 2. Fault injection method
`vsoc_buf_finish()` with `fault_lab=2`:

```c
dma_sync_single_for_cpu(vd->dev, b->dst_dma, b->len, DMA_TO_DEVICE);  /* wrong direction */
sw_crc = crc32_le(~0u, b->dst, b->len) ^ ~0u;                          /* read while mapped */
memcpy(out, b->dst, b->len);
dma_unmap_single(vd->dev, b->dst_dma, b->len, DMA_FROM_DEVICE);
```

The destination buffer is pre-filled with `0xA5` before mapping, so stale
data is recognisable.

### 3. Expected behaviour
`vsoc_test dma -n 4 -l 4096`: every received buffer equals the sent
buffer; hardware CRC = CRC of received data = reference CRC.

### 4. Actual observed behaviour

| Run | Data seen by the CPU | `dma-api/error_count` |
|---|---|---|
| faulty, coherent | **correct** — `DMA 4/4 transfers verified` | **4** |
| faulty, `swiotlb=force` | **wrong** — `first difference at byte 0: sent 0xc1, received 0xa5` | 4 |
| correct, `swiotlb=force` | correct — 4/4 | 0 |

In the corrupted runs the hardware CRC matches the reference (the device
did its job) while the CPU-side CRC is always `0x4a9d36c6`, which is
`zlib.crc32(b"\xa5" * 4096)`. The CPU read the untouched poison.

### 5. Relevant logs
From `logs/faultlab/evidence/s2_bug_swiotlb.log` (also `s2_bug_coherent.log`,
`s2_fix_swiotlb.log`):
```
DMA-API: vsoc_pcie 0000:01:00.0: device driver syncs DMA memory with different direction
  [device address=0x000000007eb01000] [size=4096 bytes]
  [mapped with DMA_FROM_DEVICE] [synced with DMA_TO_DEVICE]
WARNING: CPU: 0 PID: 62 at kernel/dma/debug.c:1149 check_sync+0x574/0x6f8
  len=4096   hw_crc=0xbab3997d sw_crc=0x4a9d36c6 ref_crc=0xbab3997d data=MISMATCH err=0 latency=70015us FAIL
  first difference at byte 0: sent 0xc1, received 0xa5
```
`device address=0x7eb01000` lies inside the swiotlb pool
(`0x7eb00000–0x7ec00000`): the device wrote into a bounce buffer, not
into the driver's buffer. In the coherent run the same warning shows
`device address=0x40382000`, the driver's buffer itself.

### 6. Waveform observations
Nothing is wrong on the device side, and the RTL waveform and bridge log
are identical for the faulty and correct drivers: the same DMA reads and
writes to the same bus addresses, with correct data. That is the point of
this scenario. The bug lives entirely in CPU-side memory ownership.

### 7. Root-cause analysis
A streaming DMA mapping transfers *ownership* of a buffer. After
`dma_map_single(..., DMA_FROM_DEVICE)` the device owns it. The CPU gets it
back only through `dma_unmap_single()` or
`dma_sync_single_for_cpu(..., DMA_FROM_DEVICE)`. The direction tells the
DMA layer which way data has to move during the hand-back:

* non-coherent cache: invalidate the CPU cache lines (for FROM_DEVICE)
* swiotlb: copy bounce buffer → original buffer (for FROM_DEVICE)

Syncing with `DMA_TO_DEVICE` asks for the opposite (copy original →
bounce, which is nothing for a CPU sync). No data comes back, and the CPU
reads what was in its buffer before the transfer.

On a coherent, non-bounced path the hand-back is a no-op whichever
direction is given, so the bug is **latent**: tests pass. Only
`DMA_API_DEBUG`, which tracks every mapping and its direction, reports it.

### 8. Software correction
```c
dma_unmap_single(vd->dev, b->dst_dma, b->len, DMA_FROM_DEVICE);  /* hand back to CPU */
sw_crc = crc32_le(~0u, b->dst, b->len) ^ ~0u;                    /* only now read it */
```
The rule: never touch a streaming buffer between map and unmap (or
between `sync_for_device` and `sync_for_cpu`), and always use the
direction the mapping was created with.

### 9. Hardware correction
None. A hardware alternative is full I/O coherency (snooping), which
removes cache maintenance but *not* bounce buffering, so drivers must be
correct regardless.

### 10. Regression test
* `test_s2_wrong_sync_latent_on_coherent_platform` — data OK, DMA-API errors > 0
* `test_s2_wrong_sync_corrupts_with_swiotlb` — data mismatch, `received 0xa5`, `sw_crc=0x4a9d36c6`
* `test_s2_correct_ownership_with_swiotlb` — 4/4 verified, 0 DMA-API errors

The driver's normal test run (`driver.sh`) also asserts
`dma-api/error_count == 0` after every feature has been exercised.
