#!/usr/bin/env bash
# Re-render the timing diagrams in docs/img from the curated VCDs
# (waveforms/curated/*.vcd.gz, committed) that the fault lab and RTL tests produced.
# The cycle windows/markers below were located in the matching bridge logs
# (logs/faultlab/evidence/*_bridge.log); a new run has different cycle numbers.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
P="python3 scripts/vcd_plot.py"
S1="clk_en_r pll_lock rst_done eng_ok gated_access csr_req_valid csr_req_write csr_req_addr"
S3="msi_req irq_status irq_level csr_req_valid csr_req_write csr_req_addr mem_req_valid mem_req_write state head"
$P waveforms/curated/s1a_bug.vcd.gz docs/img/s1a_bug.png --signals $S1 --from 0 --to 4250 \
   --mark 11:CLK_EN --mark 268:SOFT_RST_ignored --mark 4108:ring_writes_dropped \
   --title "Scenario 1a, faulty driver: reset requested 257 cycles after CLK_EN, PLL locks at ~4107"
$P waveforms/curated/s1a_fix.vcd.gz docs/img/s1a_fix.png --signals $S1 --from 0 --to 4250 \
   --mark 11:CLK_EN --mark 4109:PLL_LOCK_seen --mark 4119:RST_DONE \
   --title "Scenario 1a, fixed driver: polls PLL_LOCK, then SOFT_RST, then RST_DONE"
$P waveforms/curated/s3_bug.vcd.gz docs/img/s3_bug.png --signals $S3 --from 14125 --to 14175 \
   --mark 14139:desc_N_DONE --mark 14141:MSI --mark 14163:desc_N+1_DONE_no_MSI --mark 14165:ack_all_0xFFFFFFFF \
   --title "Scenario 3, faulty driver: completion of descriptor N+1 is acknowledged away without an interrupt"
$P waveforms/curated/s3_fix.vcd.gz docs/img/s3_fix.png --signals $S3 --from 8240 --to 8285 \
   --mark 8251:MSI --mark 8269:hardirq_acks_read_bits --mark 8274:next_desc_DONE --mark 8276:new_MSI \
   --title "Scenario 3, fixed driver: ack in hardirq first; the next completion raises a fresh MSI"
$P waveforms/curated/dma_single.vcd.gz docs/img/rtl_dma_start.png \
   --signals csr_req_valid csr_req_write csr_req_addr tail head state mem_req_valid mem_req_write mem_req_addr mem_rsp_valid crc \
   --from 30 --to 75 --mark 39:doorbell_TAIL=1 --mark 41:fetch_descriptor --mark 66:first_copy \
   --title "RTL unit test dma_single: doorbell, 6-word descriptor fetch, CRC updated per word"
$P waveforms/curated/dma_single.vcd.gz docs/img/rtl_dma_end.png \
   --signals state mem_req_valid mem_req_write mem_req_addr mem_req_wdata crc_result head done_count irq_status msi_req irq_level \
   --from 505 --to 545 --mark 537:MSI \
   --title "RTL unit test dma_single: CRC write-back, flags (DONE) write-back last, HEAD advance, interrupt"
