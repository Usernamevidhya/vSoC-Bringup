# vSoC-Bringup regression report

Generated 2026-12-10 07:15 UTC from `logs/test_results.xml`.

**Result: PASS** — 91 passed, 0 failed, 0 errors, 0 skipped, 91 total (63 s).

| Suite | Passed | Failed | Errors | Skipped | Time (s) |
|---|---|---|---|---|---|
| M2  RTL (lint, Icarus, Yosys, Verilator, header sync, mutation) | 28 | 0 | 0 | 0 | 4.8 |
| M3  QEMU device + Verilator bridge (qtest) | 10 | 0 | 0 | 0 | 0.5 |
| M4  ARM64 boot chain (incl. GDB exception-level check) | 6 | 0 | 0 | 0 | 8.2 |
| M5-7 Linux driver + user space (in guest) | 37 | 0 | 0 | 0 | 13.6 |
| M8  Fault lab (faulty vs. correct driver) | 10 | 0 | 0 | 0 | 35.5 |

## M2  RTL (lint, Icarus, Yosys, Verilator, header sync, mutation)

| Test | Result | Time (s) | Note |
|---|---|---|---|
| `test_register_offsets_match` | PASS | 0.00 |  |
| `test_bit_positions_match` | PASS | 0.00 |  |
| `test_constants_and_error_codes_match` | PASS | 0.00 |  |
| `test_lint` | PASS | 0.15 |  |
| `test_icarus_testbench` | PASS | 0.05 |  |
| `test_yosys_synthesis` | PASS | 4.58 |  |
| `test_verilator[reset_values]` | PASS | 0.04 |  |
| `test_verilator[csr_rw]` | PASS | 0.00 |  |
| `test_verilator[clock_reset_seq]` | PASS | 0.00 |  |
| `test_verilator[gated_access]` | PASS | 0.00 |  |
| `test_verilator[ring_cfg_lock]` | PASS | 0.00 |  |
| `test_verilator[dma_single]` | PASS | 0.00 |  |
| `test_verilator[dma_multi_wrap]` | PASS | 0.00 |  |
| `test_verilator[dma_64bit]` | PASS | 0.00 |  |
| `test_verilator[dma_max_len]` | PASS | 0.00 |  |
| `test_verilator[desc_not_owned]` | PASS | 0.00 |  |
| `test_verilator[desc_errors]` | PASS | 0.00 |  |
| `test_verilator[bus_error]` | PASS | 0.00 |  |
| `test_verilator[crc_vectors]` | PASS | 0.00 |  |
| `test_verilator[irq_mask_w1c]` | PASS | 0.00 |  |
| `test_verilator[irq_set_wins]` | PASS | 0.00 |  |
| `test_verilator[watchdog]` | PASS | 0.00 |  |
| `test_verilator[fault_crc_corrupt]` | PASS | 0.00 |  |
| `test_verilator[fault_drop_irq]` | PASS | 0.00 |  |
| `test_verilator[fault_delay_done]` | PASS | 0.00 |  |
| `test_verilator[fault_clkgate_midxfer]` | PASS | 0.00 |  |
| `test_verilator[soft_reset_midxfer]` | PASS | 0.00 |  |
| `test_verilator[run_stop]` | PASS | 0.00 |  |

## M3  QEMU device + Verilator bridge (qtest)

| Test | Result | Time (s) | Note |
|---|---|---|---|
| `test_dtb_layout` | PASS | 0.02 |  |
| `test_enumeration_config_space` | PASS | 0.05 |  |
| `test_mmio_reaches_rtl` | PASS | 0.05 |  |
| `test_dma_guest_ram` | PASS | 0.09 |  |
| `test_dma_above_4g` | PASS | 0.07 |  |
| `test_msi_delivery` | PASS | 0.05 |  |
| `test_msi_disabled_suppressed` | PASS | 0.05 |  |
| `test_bus_master_disabled` | PASS | 0.05 |  |
| `test_reset_propagates` | PASS | 0.05 |  |
| `test_simulator_loss_reads_all_ones` | PASS | 0.05 |  |

## M4  ARM64 boot chain (incl. GDB exception-level check)

| Test | Result | Time (s) | Note |
|---|---|---|---|
| `test_boot_mode[direct]` | PASS | 1.52 |  |
| `test_boot_mode[uboot]` | PASS | 1.57 |  |
| `test_boot_mode[tfa]` | PASS | 1.63 |  |
| `test_tfa_stage_order` | PASS | 1.67 |  |
| `test_lspci_enumeration` | PASS | 1.47 |  |
| `test_exception_levels_via_gdb` | PASS | 0.30 |  |

## M5-7 Linux driver + user space (in guest)

| Test | Result | Time (s) | Note |
|---|---|---|---|
| `test_driver[insmod]` | PASS | 8.54 |  |
| `test_driver[devnode]` | PASS | 0.00 |  |
| `test_driver[bound]` | PASS | 0.00 |  |
| `test_driver[msi_enabled]` | PASS | 0.00 |  |
| `test_driver[info]` | PASS | 0.00 |  |
| `test_driver[registers]` | PASS | 0.00 |  |
| `test_driver[dma_random]` | PASS | 0.00 |  |
| `test_driver[dma_max]` | PASS | 0.00 |  |
| `test_driver[dma_min]` | PASS | 0.00 |  |
| `test_driver[batch]` | PASS | 0.00 |  |
| `test_driver[irq_poll]` | PASS | 0.00 |  |
| `test_driver[ring_mmap]` | PASS | 0.00 |  |
| `test_driver[debugfs_regs]` | PASS | 0.00 |  |
| `test_driver[fault_crc]` | PASS | 0.00 |  |
| `test_driver[fault_delay]` | PASS | 0.00 |  |
| `test_driver[fault_stall]` | PASS | 0.00 |  |
| `test_driver[fault_clkgate]` | PASS | 0.00 |  |
| `test_driver[fault_dropirq]` | PASS | 0.00 |  |
| `test_driver[rpm_suspended]` | PASS | 0.00 |  |
| `test_driver[rpm_resume_xfer]` | PASS | 0.00 |  |
| `test_driver[rpm_counts]` | PASS | 0.00 |  |
| `test_driver[stats]` | PASS | 0.00 |  |
| `test_driver[bad_len]` | PASS | 0.00 |  |
| `test_driver[dma_api_clean]` | PASS | 0.00 |  |
| `test_driver[rmmod]` | PASS | 0.00 |  |
| `test_driver[devnode_gone]` | PASS | 0.00 |  |
| `test_driver[reinsmod]` | PASS | 0.00 |  |
| `test_driver[dma_after_reload]` | PASS | 0.00 |  |
| `test_driver_intx[insmod]` | PASS | 2.62 |  |
| `test_driver_intx[intx_mode]` | PASS | 0.00 |  |
| `test_driver_intx[msi_disabled]` | PASS | 0.00 |  |
| `test_driver_intx[dma]` | PASS | 0.00 |  |
| `test_driver_intx[batch]` | PASS | 0.00 |  |
| `test_driver_intx[irq_poll]` | PASS | 0.00 |  |
| `test_driver_reports_exception_level` | PASS | 0.00 |  |
| `test_no_kernel_warnings_in_normal_operation` | PASS | 0.00 |  |
| `test_tracepoints_and_function_graph` | PASS | 2.47 |  |

## M8  Fault lab (faulty vs. correct driver)

| Test | Result | Time (s) | Note |
|---|---|---|---|
| `test_s1a_reset_before_pll_lock_fails` | PASS | 3.93 |  |
| `test_s1a_correct_sequencing_works` | PASS | 1.42 |  |
| `test_s1b_dump_without_pm_reference_reads_gated` | PASS | 1.87 |  |
| `test_s1b_dump_with_pm_reference_ok` | PASS | 1.82 |  |
| `test_s2_wrong_sync_latent_on_coherent_platform` | PASS | 1.77 |  |
| `test_s2_wrong_sync_corrupts_with_swiotlb` | PASS | 1.73 |  |
| `test_s2_correct_ownership_with_swiotlb` | PASS | 1.62 |  |
| `test_s3_ack_after_processing_loses_completions` | PASS | 18.62 |  |
| `test_s3_ack_first_and_drain_loses_nothing` | PASS | 2.62 |  |
| `test_report_quotes_exist_in_evidence` | PASS | 0.05 |  |
