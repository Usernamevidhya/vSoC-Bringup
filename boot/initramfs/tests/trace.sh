#!/bin/sh
# Kernel tracing: vsoc tracepoints + function_graph on the IRQ path.
T=/sys/kernel/tracing
insmod /opt/vsoc/modules/vsoc_pcie.ko || exit 1
echo 0 > $T/tracing_on
echo > $T/trace
echo 1 > $T/events/vsoc/enable
echo 1 > $T/tracing_on
vsoc_test batch -n 4 -l 256 || exit 1
echo 0 > $T/tracing_on
echo "=== vsoc tracepoints"
grep -E "vsoc_" $T/trace | sed 's/^ *//' | head -40
N_SUB=$(grep -c "vsoc_submit:" $T/trace); N_CMP=$(grep -c "vsoc_complete:" $T/trace)
echo "TRACE submits=$N_SUB completes=$N_CMP"
echo "=== function_graph: vsoc_hardirq / vsoc_irq_thread"
echo 0 > $T/events/vsoc/enable
echo vsoc_hardirq vsoc_irq_thread > $T/set_graph_function 2>/dev/null
echo function_graph > $T/current_tracer
echo > $T/trace
echo 1 > $T/tracing_on
vsoc_test dma -n 1 -l 64 > /dev/null
echo 0 > $T/tracing_on
grep -E "vsoc_|readl|writel|complete|\}" $T/trace | head -30
G=$(grep -c "vsoc_hardirq" $T/trace)     # count before switching tracer (that clears the buffer)
echo nop > $T/current_tracer
echo "TRACE graph_hits=$G"
[ "$N_SUB" -ge 4 ] && [ "$N_CMP" -ge 4 ] && [ "$G" -ge 1 ]
