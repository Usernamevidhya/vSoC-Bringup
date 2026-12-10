#!/bin/sh
# Fault lab runner. Kernel command line selects the case and driver variant:
#   vsoc.case=1a|1b|2|3   scenario
#   vsoc.fl=N             vsoc_pcie fault_lab=N (0 = correct driver)
# Output lines "FL key=value" are parsed by tests/faultlab/test_faultlab.py.
CASE=""; FL=0; WORK=0
for a in $(cat /proc/cmdline); do
    case "$a" in
        vsoc.case=*) CASE=${a#vsoc.case=} ;;
        vsoc.fl=*) FL=${a#vsoc.fl=} ;;
        vsoc.work=*) WORK=${a#vsoc.work=} ;;      # irq_thread_work_us (race amplifier)
        vsoc.runs=*) VSOC_RUNS=${a#vsoc.runs=} ;; # scenario 3 bursts
    esac
done
T=/sys/kernel/tracing
D=/sys/kernel/debug/vsoc0
echo "FL case=$CASE fault_lab=$FL irq_thread_work_us=$WORK swiotlb_force=$(grep -c swiotlb=force /proc/cmdline)"

trace_on()  { echo > $T/trace; echo 1 > $T/events/vsoc/enable; echo 1 > $T/tracing_on; }
trace_off() { echo 0 > $T/tracing_on; }
trace_dump() { echo "--- ftrace (vsoc events)"; sed -n 's/^ *//p' $T/trace | grep "vsoc_" | head -${1:-60}; }

insmod /opt/vsoc/modules/vsoc_pcie.ko fault_lab=$FL irq_thread_work_us=$WORK
echo "FL insmod_rc=$?"
dmesg | grep vsoc_pcie | sed 's/^/  /'

case "$CASE" in
1a)  # engine reset requested before the clock is stable
    vsoc_test registers; echo "FL registers_rc=$?"
    S=$(cat $D/regs 2>/dev/null | grep CLK_RST)
    echo "FL clk_rst_line=$(echo $S | tr ' ' '_')"
    vsoc_test dma -n 1 -l 64; echo "FL dma_rc=$?"
    dmesg | grep -E "vsoc_pcie" | tail -4 | sed 's/^/  /'
    ;;
1b)  # register dump while runtime PM has gated the engine clock
    trace_on
    vsoc_test dma -n 1 -l 64 > /dev/null; echo "FL dma_rc=$?"
    sleep 0.3                                  # > 50 ms autosuspend delay
    echo "FL runtime_status=$(cat /sys/bus/pci/devices/0000:01:00.0/power/runtime_status)"
    vsoc_test registers; echo "FL registers_rc=$?"
    trace_off
    trace_dump 20
    grep gated_accesses $D/stats | sed 's/ \+/=/;s/^/FL /'
    ;;
2)   # DMA ownership: data the CPU reads after the transfer
    echo "FL dma_api_errors_before=$(cat /sys/kernel/debug/dma-api/error_count)"
    vsoc_test dma -n 4 -l 4096; echo "FL dma_rc=$?"
    echo "FL dma_api_errors_after=$(cat /sys/kernel/debug/dma-api/error_count)"
    dmesg | grep -E "DMA-API|software IO TLB" | head -6 | sed 's/^/  /'
    ;;
3)   # interrupt acknowledge race: many small back-to-back completions
    trace_on
    LOST=0; RUNS=${VSOC_RUNS:-12}
    i=0
    while [ $i -lt $RUNS ]; do
        OUT=$(vsoc_test batch -n 63 -l 4 2>&1)
        echo "  run $i: $OUT"
        TO=$(echo "$OUT" | sed -n 's/.*timed_out=\([0-9]*\).*/\1/p')
        [ "${TO:-0}" -gt 0 ] && LOST=$((LOST + 1))
        i=$((i + 1))
    done
    trace_off
    echo "FL batches=$RUNS batches_with_lost_completion=$LOST"
    grep -E "irqs|spurious|timeouts|recoveries" $D/stats | sed 's/ \+/=/;s/^/FL /'
    echo "--- ftrace around the first recovery (if any)"
    N=$(grep -n "vsoc_recover" $T/trace | head -1 | cut -d: -f1)
    if [ -n "$N" ]; then
        sed -n "$((N > 14 ? N - 14 : 1)),$((N + 4))p" $T/trace | sed 's/^ *//'
    else
        echo "(no recovery happened)"; trace_dump 16
    fi
    dmesg | grep -E "recovery" | head -3 | sed 's/^/  /'
    ;;
*)
    echo "FL error=unknown_case"; exit 2 ;;
esac
exit 0
