/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Performance analysis subsystem - kernel events to Common Trace Format writer
 *
 * Event stream conforms to the metadata stream located under
 * perf/tsdl/metadata.
 *
 * Copyright 2025 Phoenix Systems
 * Author: Adam Greloch
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _TRACE_EVENTS_H_
#define _TRACE_EVENTS_H_

#include "include/perf.h"
#include "include/syscalls.h"
#include "hal/types.h"
#include "proc/proc.h"
#include "trace.h"


#define TRACE_TID_UNTRACED 0xffffU


/* NOTE: must mirror tsdl/metadata event IDs. */
enum {
	TRACE_EVENT_INTERRUPT_ENTER = 0x20,
	TRACE_EVENT_INTERRUPT_EXIT = 0x21,
	TRACE_EVENT_THREAD_SCHEDULING = 0x22,
	TRACE_EVENT_THREAD_PREEMPTED = 0x23,
	TRACE_EVENT_THREAD_ENQUEUED = 0x24,
	TRACE_EVENT_THREAD_WAKING = 0x25,
	TRACE_EVENT_THREAD_CREATE = 0x26,
	TRACE_EVENT_THREAD_END = 0x27,
	TRACE_EVENT_SYSCALL_ENTER = 0x28,
	TRACE_EVENT_SYSCALL_EXIT = 0x29,
	TRACE_EVENT_SCHED_ENTER = 0x2a,
	TRACE_EVENT_SCHED_EXIT = 0x2b,
	TRACE_EVENT_LOCK_NAME = 0x2c,
	TRACE_EVENT_LOCK_SET_ENTER = 0x2d,
	TRACE_EVENT_LOCK_SET_ACQUIRED = 0x2e,
	TRACE_EVENT_LOCK_SET_EXIT = 0x2f,
	TRACE_EVENT_LOCK_CLEAR = 0x30,
	TRACE_EVENT_THREAD_PRIORITY = 0x31,
	TRACE_EVENT_PROCESS_KILL = 0x32,
	TRACE_EVENT_PROCESS_EXEC = 0x33,
	TRACE_EVENT_MSG_SEND_ENTER = 0x34,
	TRACE_EVENT_MSG_SEND_EXIT = 0x35,
	TRACE_EVENT_MSG_RECV = 0x36,
	TRACE_EVENT_MSG_RESPOND = 0x37,
};


#define TRACE_EVENT_FIRST TRACE_EVENT_INTERRUPT_ENTER
#define TRACE_EVENT_COUNT (TRACE_EVENT_MSG_RESPOND - TRACE_EVENT_FIRST + 1)


void trace_writeEvent(u8 cpuChan, u8 event, const void *data, size_t sz, u32 *ts);


/*
 * Updates lock epoch counter. If lock hasn't been used in this trace epoch,
 * emits LOCK_NAME event.
 */
void _trace_updateLockEpoch(lock_t *lock);


/*
 * WARN: eventually consistent - events racing with trace_start() or
 * trace_stop() may be lost.
 */
typedef struct {
	unsigned int recorded; /* Bit (id - TRACE_EVENT_FIRST) of each recorded event, 0 when tracing is off */
	int filter;            /* If nonzero, restricts trace to threads with trace epoch equal to `epoch` */
	int epoch;
} trace_state_t;


_Static_assert(TRACE_EVENT_COUNT <= 8 * sizeof(((trace_state_t *)0)->recorded), "trace_state.recorded too small for event ids");


extern trace_state_t trace_state;


static inline int trace_isRecorded(u8 event)
{
	unsigned int recorded = atomic_load_uint(&trace_state.recorded, __ATOMIC_RELAXED);
	return ((recorded & (1U << ((u32)event - (u32)TRACE_EVENT_FIRST))) != 0U) ? 1 : 0;
}


static inline int trace_isTraced(int epoch)
{
	if (atomic_load_int(&trace_state.filter, __ATOMIC_RELAXED) == 0) {
		return 1;
	}
	return (epoch == atomic_load_int(&trace_state.epoch, __ATOMIC_RELAXED)) ? 1 : 0;
}


static inline int trace_threadEpoch(const thread_t *t)
{
	return atomic_load_int(&t->traceEpoch, __ATOMIC_RELAXED);
}


static inline void trace_setThreadEpoch(thread_t *t, int epoch)
{
	atomic_store_int(&t->traceEpoch, epoch, __ATOMIC_RELAXED);
}


static inline void trace_setProcessEpoch(process_t *process, int epoch)
{
	atomic_store_int(&process->traceEpoch, epoch, __ATOMIC_RELAXED);
}


static inline void trace_initProcess(process_t *process, const process_t *parent)
{
	int parentEpoch = (parent != NULL) ? atomic_load_int(&parent->traceEpoch, __ATOMIC_RELAXED) : 0;
	trace_setProcessEpoch(process, trace_processEpoch(process_getPid(process), parentEpoch));
}


static inline void trace_initThread(thread_t *t, const process_t *process)
{
	trace_setThreadEpoch(t, atomic_load_int(&process->traceEpoch, __ATOMIC_RELAXED));
}


static inline void trace_msgSetSender(kmsg_t *kmsg, const thread_t *sender)
{
	kmsg->traceEpoch = trace_threadEpoch(sender);
}


#define TRACE_EVENT_BODY_CHAN_IF(chan, traced, event_id, ev, ts, ...) \
	do { \
		if (trace_isRecorded(event_id) == 0) { \
			return; \
		} \
		__atomic_thread_fence(__ATOMIC_ACQUIRE); \
		if ((traced) == 0) { \
			return; \
		} \
		__VA_ARGS__ trace_writeEvent((chan), (event_id), &(ev), sizeof(ev), (ts)); \
	} while (0)

#define TRACE_EVENT_BODY_CHAN(chan, event_id, ev, ts, ...) TRACE_EVENT_BODY_CHAN_IF((chan), 1, (event_id), (ev), (ts), __VA_ARGS__)


/*
 * NOTE: The ev structure passed to PERF_{META,EVENT,THREAD_EVENT}_BODY must
 * match the field struct declared in the tsdl/metadata for a given event_id.
 */
#define TRACE_META_BODY(event_id, ev, ts, ...)  TRACE_EVENT_BODY_CHAN((u8)(trace_channel_meta), (event_id), (ev), (ts), __VA_ARGS__)
#define TRACE_EVENT_BODY(event_id, ev, ts, ...) TRACE_EVENT_BODY_CHAN((u8)(trace_channel_event), (event_id), (ev), (ts), __VA_ARGS__)
#define TRACE_THREAD_EVENT_BODY(t, event_id, ev, ts, ...) \
	TRACE_EVENT_BODY_CHAN_IF((u8)(trace_channel_event), trace_isTraced(trace_threadEpoch(t)), (event_id), (ev), (ts), __VA_ARGS__)


/* assumes lock->spinlock is set */
static inline void _trace_eventLockName(const lock_t *lock)
{
	struct {
		u32 lid;
		char name[16];
	} __attribute__((packed)) ev;

	TRACE_META_BODY(TRACE_EVENT_LOCK_NAME, ev, NULL, {
		/*
		 * It's safe to downcast kernel space lock address on 64-bit MMU targets to 32-bit.
		 * Kernel space is contiguous on MMU and its address range doesn't exceed 32-bits,
		 * so if we crop 64-bit lock_t address to 32-bit it will stay unique.
		 * On NOMMU it isn't necessarily contiguous, but sane NOMMU targets are 32-bit,
		 * so there's no downcast.
		 */
		ev.lid = (u32)(ptr_t)lock;
		(void)hal_strcpy(ev.name, lock->name);
	});
}


/* assumes lock->spinlock is set */
static inline void _trace_eventLockSetEnter(lock_t *lock, const thread_t *t)
{
	struct {
		u16 tid;
		u32 lid;
	} __attribute__((packed)) ev;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_LOCK_SET_ENTER, ev, NULL, {
		_trace_updateLockEpoch(lock);
		ev.tid = (u16)proc_getTid(t);
		ev.lid = (u32)(ptr_t)lock;
	});
}


/* assumes lock->spinlock is set */
static inline void _trace_eventLockSetExit(lock_t *lock, const thread_t *t, int ret)
{
	struct {
		u16 tid;
		u32 lid;
	} __attribute__((packed)) ev;
	u32 ts = 0;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_LOCK_SET_EXIT, ev, &ts, {
		_trace_updateLockEpoch(lock);
		ev.tid = (u16)proc_getTid(t);
		ev.lid = (u32)(ptr_t)lock;
	});

	if (ret == EOK) {
		/* reuse lock_set_exit timestamp so that there is no gap between events */
		TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_LOCK_SET_ACQUIRED, ev, &ts, {
			/* epoch already updated */
			ev.tid = (u16)proc_getTid(t);
			ev.lid = (u32)(ptr_t)lock;
		});
	}
}


/* assumes lock->spinlock is set */
static inline void _trace_eventLockClear(lock_t *lock, const thread_t *t)
{
	struct {
		u16 tid;
		u32 lid;
	} __attribute__((packed)) ev;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_LOCK_CLEAR, ev, NULL, {
		_trace_updateLockEpoch(lock);
		ev.tid = (u16)proc_getTid(t);
		ev.lid = (u32)(ptr_t)lock;
	});
}


/* parasoft-suppress-next-line MISRAC2012-RULE_2_1-h "False positive, function already marked as unused" */
MAYBE_UNUSED static inline void trace_eventInterruptEnter(unsigned int n)
{
	u8 ev = 0;
	TRACE_EVENT_BODY(TRACE_EVENT_INTERRUPT_ENTER, ev, NULL, { ev = (u8)n; });
}


/* parasoft-suppress-next-line MISRAC2012-RULE_2_1-h "False positive, function already marked as unused" */
MAYBE_UNUSED static inline void trace_eventInterruptExit(unsigned int n)
{
	u8 ev = 0;
	TRACE_EVENT_BODY(TRACE_EVENT_INTERRUPT_EXIT, ev, NULL, { ev = (u8)n; });
}


static inline void trace_eventThreadScheduling(const thread_t *prev, const thread_t *t)
{
	u16 ev = 0;
	TRACE_EVENT_BODY(TRACE_EVENT_THREAD_SCHEDULING, ev, NULL, {
		if (trace_isTraced(trace_threadEpoch(t)) != 0) {
			ev = (u16)proc_getTid(t);
		}
		else if ((prev == NULL) || (trace_isTraced(trace_threadEpoch(prev)) != 0)) {
			ev = (u16)TRACE_TID_UNTRACED;
		}
		else {
			return;
		}
	});
}


static inline void trace_eventThreadPreempted(const thread_t *t)
{
	u16 ev = 0;
	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_THREAD_PREEMPTED, ev, NULL, { ev = (u16)proc_getTid(t); });
}


static inline void trace_eventThreadEnqueued(const thread_t *t)
{
	u16 ev = 0;
	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_THREAD_ENQUEUED, ev, NULL, { ev = (u16)proc_getTid(t); });
}


static inline void trace_eventThreadWaking(const thread_t *t)
{
	u16 ev = 0;
	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_THREAD_WAKING, ev, NULL, { ev = (u16)proc_getTid(t); });
}


static inline void trace_eventThreadMeta(u8 id, const thread_t *t)
{
	struct {
		u16 pid;
		u16 tid;
		s8 priority;
		char name[128];
	} __attribute__((packed)) ev;

	TRACE_META_BODY(id, ev, NULL, {
		ev.tid = (u16)proc_getTid(t);
		ev.priority = (s8)t->priority;

		if (t->process != NULL) {
			ev.pid = (u16)process_getPid(t->process);
			process_getName(t->process, ev.name, sizeof(ev.name));
		}
		else {
			ev.pid = 0;
			hal_memcpy(ev.name, "[kernel]", sizeof("[kernel]"));
		}
	});
}


static inline void trace_eventThreadCreate(const thread_t *t)
{
	trace_eventThreadMeta(TRACE_EVENT_THREAD_CREATE, t);
}


static inline void trace_eventThreadEnd(const thread_t *t)
{
	struct {
		u16 pid;
		u16 tid;
	} __attribute__((packed)) ev;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_THREAD_END, ev, NULL, {
		ev.pid = (u16)process_getPid(t->process);
		ev.tid = (u16)proc_getTid(t);
	});
}


static inline void trace_eventSyscallEnter(unsigned int n, const thread_t *t)
{
	struct {
		u8 n;
		u16 tid;
	} __attribute__((packed)) ev;

	_Static_assert((u64)syscall_count <= (1UL << 8U * sizeof(u8)) - 1UL, "u8 is too small for syscall ID");
	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_SYSCALL_ENTER, ev, NULL, {
		ev.n = (u8)n;
		ev.tid = (u16)proc_getTid(t);
	});
}


static inline void trace_eventSyscallExit(unsigned int n, const thread_t *t)
{
	struct {
		u8 n;
		u16 tid;
	} __attribute__((packed)) ev;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_SYSCALL_EXIT, ev, NULL, {
		ev.n = (u8)n;
		ev.tid = (u16)proc_getTid(t);
	});
}


static inline void trace_eventSchedEnter(unsigned int cpuId)
{
	u8 ev = 0;
	TRACE_EVENT_BODY(TRACE_EVENT_SCHED_ENTER, ev, NULL, { ev = (u8)cpuId; });
}


static inline void trace_eventSchedExit(unsigned int cpuId)
{
	u8 ev = 0;
	TRACE_EVENT_BODY(TRACE_EVENT_SCHED_EXIT, ev, NULL, { ev = (u8)cpuId; });
}


static inline void trace_eventThreadPriority(const thread_t *t, priority_t priority)
{
	struct {
		u16 tid;
		s8 priority;
	} __attribute__((packed)) ev;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_THREAD_PRIORITY, ev, NULL, {
		ev.tid = (u16)proc_getTid(t);
		ev.priority = (s8)priority;
	});
}


static inline void trace_eventProcessKill(const process_t *p)
{
	u16 pid;

	TRACE_EVENT_BODY(TRACE_EVENT_PROCESS_KILL, pid, NULL, {
		pid = (u16)process_getPid(p);
	});
}


static inline void trace_eventProcessExec(const thread_t *t)
{
	trace_eventThreadMeta(TRACE_EVENT_PROCESS_EXEC, t);
}


static inline int trace_isMsgTraced(const thread_t *t, const kmsg_t *kmsg)
{
	/* kmsg->traceEpoch is ordered by the port spinlock */
	return ((trace_isTraced(trace_threadEpoch(t)) != 0) || (trace_isTraced(kmsg->traceEpoch) != 0)) ? 1 : 0;
}


static inline void trace_eventMsgSendEnter(const thread_t *t, u32 port, const kmsg_t *kmsg, const port_t *p, const msg_t *msg)
{
	struct {
		u16 tid;
		u32 port;
		u32 mid;
		u16 dstPid;
		u32 type;
		u32 isize;
		u32 osize;
	} __attribute__((packed)) ev;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_MSG_SEND_ENTER, ev, NULL, {
		ev.tid = (u16)proc_getTid(t);
		ev.port = port;
		/* this ptr downcast is safe on 64-bit, as in _trace_eventLockName */
		ev.mid = (u32)(ptr_t)kmsg;
		ev.dstPid = (p->owner != NULL) ? (u16)process_getPid(p->owner) : 0U;
		ev.type = (u32)msg->type;
		ev.isize = (u32)msg->i.size;
		ev.osize = (u32)msg->o.size;
	});
}


static inline void trace_eventMsgSendExit(const thread_t *t, const kmsg_t *kmsg, int err)
{
	struct {
		u16 tid;
		u32 mid;
		s32 err;
	} __attribute__((packed)) ev;

	TRACE_THREAD_EVENT_BODY(t, TRACE_EVENT_MSG_SEND_EXIT, ev, NULL, {
		ev.tid = (u16)proc_getTid(t);
		ev.mid = (u32)(ptr_t)kmsg;
		ev.err = (s32)err;
	});
}


static inline void trace_eventMsgRecv(const thread_t *t, u32 port, const kmsg_t *kmsg)
{
	struct {
		u16 tid;
		u32 port;
		u32 mid;
	} __attribute__((packed)) ev;

	TRACE_EVENT_BODY_CHAN_IF((u8)(trace_channel_event), trace_isMsgTraced(t, kmsg), TRACE_EVENT_MSG_RECV, ev, NULL, {
		ev.tid = (u16)proc_getTid(t);
		ev.port = port;
		ev.mid = (u32)(ptr_t)kmsg;
	});
}


static inline void trace_eventMsgRespond(const thread_t *t, u32 port, const kmsg_t *kmsg, int err)
{
	struct {
		u16 tid;
		u32 port;
		u32 mid;
		s32 err;
	} __attribute__((packed)) ev;

	TRACE_EVENT_BODY_CHAN_IF((u8)(trace_channel_event), trace_isMsgTraced(t, kmsg), TRACE_EVENT_MSG_RESPOND, ev, NULL, {
		ev.tid = (u16)proc_getTid(t);
		ev.port = port;
		ev.mid = (u32)(ptr_t)kmsg;
		ev.err = (s32)err;
	});
}


#endif
