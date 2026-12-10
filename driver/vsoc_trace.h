/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Tracepoints for vsoc_pcie. Enable at runtime with
 *   echo 1 > /sys/kernel/tracing/events/vsoc/enable
 *   cat /sys/kernel/tracing/trace
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM vsoc

#if !defined(_VSOC_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _VSOC_TRACE_H

#include <linux/tracepoint.h>

TRACE_EVENT(vsoc_submit,
	TP_PROTO(u32 slot, u32 seq, u32 len, u32 tail),
	TP_ARGS(slot, seq, len, tail),
	TP_STRUCT__entry(
		__field(u32, slot)
		__field(u32, seq)
		__field(u32, len)
		__field(u32, tail)
	),
	TP_fast_assign(
		__entry->slot = slot;
		__entry->seq = seq;
		__entry->len = len;
		__entry->tail = tail;
	),
	TP_printk("slot=%u seq=%u len=%u doorbell_tail=%u",
		  __entry->slot, __entry->seq, __entry->len, __entry->tail)
);

TRACE_EVENT(vsoc_hardirq,
	TP_PROTO(u32 status, bool acked),
	TP_ARGS(status, acked),
	TP_STRUCT__entry(
		__field(u32, status)
		__field(bool, acked)
	),
	TP_fast_assign(
		__entry->status = status;
		__entry->acked = acked;
	),
	TP_printk("irq_status=0x%x acked_in_hardirq=%d", __entry->status, __entry->acked)
);

TRACE_EVENT(vsoc_complete,
	TP_PROTO(u32 slot, u32 seq, u32 hw_err, u32 crc, u64 latency_ns),
	TP_ARGS(slot, seq, hw_err, crc, latency_ns),
	TP_STRUCT__entry(
		__field(u32, slot)
		__field(u32, seq)
		__field(u32, hw_err)
		__field(u32, crc)
		__field(u64, latency_ns)
	),
	TP_fast_assign(
		__entry->slot = slot;
		__entry->seq = seq;
		__entry->hw_err = hw_err;
		__entry->crc = crc;
		__entry->latency_ns = latency_ns;
	),
	TP_printk("slot=%u seq=%u hw_err=%u crc=0x%08x latency_ns=%llu",
		  __entry->slot, __entry->seq, __entry->hw_err, __entry->crc,
		  __entry->latency_ns)
);

TRACE_EVENT(vsoc_thread_done,
	TP_PROTO(u32 reclaimed, u32 passes),
	TP_ARGS(reclaimed, passes),
	TP_STRUCT__entry(
		__field(u32, reclaimed)
		__field(u32, passes)
	),
	TP_fast_assign(
		__entry->reclaimed = reclaimed;
		__entry->passes = passes;
	),
	TP_printk("reclaimed=%u passes=%u", __entry->reclaimed, __entry->passes)
);

TRACE_EVENT(vsoc_recover,
	TP_PROTO(const char *why, u32 outstanding),
	TP_ARGS(why, outstanding),
	TP_STRUCT__entry(
		__string(why, why)
		__field(u32, outstanding)
	),
	TP_fast_assign(
		__assign_str(why);
		__entry->outstanding = outstanding;
	),
	TP_printk("reason=%s outstanding=%u", __get_str(why), __entry->outstanding)
);

TRACE_EVENT(vsoc_rpm,
	TP_PROTO(bool resume, u32 clk_rst),
	TP_ARGS(resume, clk_rst),
	TP_STRUCT__entry(
		__field(bool, resume)
		__field(u32, clk_rst)
	),
	TP_fast_assign(
		__entry->resume = resume;
		__entry->clk_rst = clk_rst;
	),
	TP_printk("%s clk_rst=0x%08x", __entry->resume ? "resume(clock on)" : "suspend(clock gated)",
		  __entry->clk_rst)
);

#endif /* _VSOC_TRACE_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE vsoc_trace
#include <trace/define_trace.h>
