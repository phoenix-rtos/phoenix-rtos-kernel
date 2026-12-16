/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Performance analysis subsystem - CTF backend
 *
 * Copyright 2025 Phoenix Systems
 * Author: Adam Greloch
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */


#include "include/perf.h"
#include "buffer.h"
#include "trace-events.h"
#include "trace.h"


trace_state_t trace_state;


static struct {
	spinlock_t spinlock;

	/* guarded by spinlock */
	int running;
	int stopped;
	int startPending; /* trace_start guard flag */
	trace_range_t ranges[PERF_TRACE_MAX_RANGES];
	size_t nranges;
	u32 recordedEvents;

	u64 prev;
	unsigned int flags;

	u8 errorFlags;
	u64 eventDelayCount;
	u64 eventDelayTsOffset; /* offset relative to startTimestamp */
	u64 startTimestamp;
} trace_common;


/* always recorded events set to 0 so they don't get masked out with ~groupsToEvents() */
static const unsigned int eventGroups[TRACE_EVENT_COUNT] = {
	[TRACE_EVENT_INTERRUPT_ENTER - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_IRQ,
	[TRACE_EVENT_INTERRUPT_EXIT - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_IRQ,
	[TRACE_EVENT_THREAD_SCHEDULING - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SCHED,
	[TRACE_EVENT_THREAD_PREEMPTED - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SCHED,
	[TRACE_EVENT_THREAD_ENQUEUED - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SCHED,
	[TRACE_EVENT_THREAD_WAKING - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SCHED,
	[TRACE_EVENT_SCHED_ENTER - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SCHED,
	[TRACE_EVENT_SCHED_EXIT - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SCHED,
	[TRACE_EVENT_SYSCALL_ENTER - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SYSCALL,
	[TRACE_EVENT_SYSCALL_EXIT - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_SYSCALL,
	[TRACE_EVENT_LOCK_SET_ENTER - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_LOCK,
	[TRACE_EVENT_LOCK_SET_ACQUIRED - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_LOCK,
	[TRACE_EVENT_LOCK_SET_EXIT - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_LOCK,
	[TRACE_EVENT_LOCK_CLEAR - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_LOCK,
	[TRACE_EVENT_THREAD_PRIORITY - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_PRIO,
	[TRACE_EVENT_MSG_SEND_ENTER - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_IPC,
	[TRACE_EVENT_MSG_SEND_EXIT - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_IPC,
	[TRACE_EVENT_MSG_RECV - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_IPC,
	[TRACE_EVENT_MSG_RESPOND - TRACE_EVENT_FIRST] = PERF_TRACE_EVENTS_IPC,
};


#define TRACE_NON_MONOTONICITY (1U << 1)
#define TRACE_EVENT_DELAYED    (1U << 2)
#define TRACE_BUFFER_WRITE_ERR (1U << 3)
#define TRACE_EVENT_DISCARDED  (1U << 4)


static u32 _getUsFromStart(void)
{
	u64 now = (u64)hal_timerGetUs();

	if (now < trace_common.prev) {
		trace_common.errorFlags |= TRACE_NON_MONOTONICITY;
		now = trace_common.prev;
	}

	trace_common.prev = now;

	/* Intentional downcast to u32 - traces >1h are not supported */
	return (u32)(now - trace_common.startTimestamp);
}


static void _writeEvent(u8 cpuChan, u8 event, const void *data, size_t sz, u32 *ts)
{
	u32 eventTs;
	ssize_t ret, try = 0;
	size_t eventSz = sizeof(eventTs) + sizeof(event) + sz;
	size_t avail;
	u8 chan = cpuChan + (u8)hal_cpuGetID() * (u8)trace_channel_count;

	struct {
		u32 ts;
		u8 eventId;
	} __attribute__((packed)) ev;

	if (ts == NULL || *ts == 0U) {
		eventTs = _getUsFromStart();
		if (ts != NULL) {
			*ts = eventTs;
		}
	}
	else {
		/* use timestamp provided by the caller */
		eventTs = *ts;
	}

	ret = _trace_bufferAvail(chan);
	if (ret < 0) {
		trace_common.errorFlags |= TRACE_BUFFER_WRITE_ERR;
		return;
	}

	avail = (size_t)ret;
	if (avail < eventSz) {
		if ((trace_common.flags & PERF_TRACE_FLAG_ROLLING) != 0U) {
			(void)_trace_bufferDiscard(chan, eventSz - avail);
		}
		else {
			try = _trace_bufferWaitUntilAvail(chan, eventSz);
			if (try < 0) {
				trace_common.errorFlags |= TRACE_EVENT_DISCARDED;
				return;
			}
		}
	}

	ev.ts = eventTs;
	ev.eventId = event;
	ret = _trace_bufferWrite(chan, &ev, sizeof(ev));
	if (ret == (ssize_t)sizeof(ev)) {
		ret = _trace_bufferWrite(chan, data, sz);
	}

	if (ret < 0) {
		trace_common.errorFlags |= TRACE_BUFFER_WRITE_ERR;
	}
	if (try > 0) {
		/*
		 * Record first occurrence of event delay to caution the user about possible
		 * loss of timestamp precision. This may happen if e.g. the buffer is implemented as RTT
		 * and the receiver (debug probe) can't keep up with the event generation rate
		 */
		trace_common.errorFlags |= TRACE_EVENT_DELAYED;
		trace_common.eventDelayCount++;
		trace_common.eventDelayTsOffset = _getUsFromStart();
	}
}


/* WARN: should be callable from interrupt handler */
void trace_writeEvent(u8 cpuChan, u8 event, const void *data, size_t sz, u32 *ts)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&trace_common.spinlock, &sc);
	if (trace_common.running != 0) {
		_writeEvent(cpuChan, event, data, sz, ts);
	}
	hal_spinlockClear(&trace_common.spinlock, &sc);
}


void _trace_updateLockEpoch(lock_t *lock)
{
	int epoch = atomic_load_int(&trace_state.epoch, __ATOMIC_RELAXED);
	int prev = _proc_lockSetTraceEpoch(lock, epoch);

	if (prev != epoch) {
		_trace_eventLockName(lock);
	}
}


static u32 groupsToEvents(unsigned int groups)
{
	u32 i, events = 0;

	for (i = 0; i < (u32)TRACE_EVENT_COUNT; i++) {
		if ((eventGroups[i] & groups) != 0U) {
			events |= 1UL << i;
		}
	}

	return events;
}


static int _pidInRanges(int pid)
{
	size_t i;

	for (i = 0; i < trace_common.nranges; i++) {
		if ((pid >= trace_common.ranges[i].lo) && (pid <= trace_common.ranges[i].hi)) {
			return 1;
		}
	}

	return 0;
}


int trace_processEpoch(int pid, int parentEpoch)
{
	spinlock_ctx_t sc;
	int epoch = parentEpoch;

	hal_spinlockSet(&trace_common.spinlock, &sc);
	if ((atomic_load_int(&trace_state.filter, __ATOMIC_RELAXED) != 0) && (_pidInRanges(pid) != 0)) {
		epoch = atomic_load_int(&trace_state.epoch, __ATOMIC_RELAXED);
	}
	hal_spinlockClear(&trace_common.spinlock, &sc);

	return epoch;
}


static void _emitThreadsCb(void *arg, threadinfo_t *tinfo)
{
	struct {
		u16 pid;
		u16 tid;
		s8 priority;
		char name[128];
	} __attribute__((packed)) ev;

	ev.tid = (u16)tinfo->tid;
	ev.priority = (s8)tinfo->priority;
	ev.pid = (u16)tinfo->pid;

	hal_memcpy(ev.name, tinfo->name, sizeof(tinfo->name));

	_writeEvent((u8)trace_channel_meta, TRACE_EVENT_THREAD_CREATE, &ev, sizeof(ev), NULL);
}


static void _emitThreadinfo(void)
{
	proc_threadsIter(PH_THREADINFO_TID | PH_THREADINFO_PRIO | PH_THREADINFO_NAME, _emitThreadsCb, NULL);
}


static int markProcessesToTrace(void)
{
	trace_range_t range;
	size_t i, nranges;
	spinlock_ctx_t sc;
	int epoch, n;

	hal_spinlockSet(&trace_common.spinlock, &sc);
	nranges = trace_common.nranges;
	epoch = atomic_load_int(&trace_state.epoch, __ATOMIC_RELAXED);
	hal_spinlockClear(&trace_common.spinlock, &sc);

	for (i = 0; i < nranges; i++) {
		range = trace_common.ranges[i];
		n = proc_setTraceEpochInRange(range.lo, range.hi, epoch);
		if ((n == 0) && (range.lo == range.hi)) {
			return -ESRCH;
		}
	}

	return EOK;
}


static void _enableTracing(int enable)
{
	trace_common.running = enable;
	atomic_store_uint(&trace_state.recorded, (enable != 0) ? trace_common.recordedEvents : 0U, __ATOMIC_RELEASE);
	_hal_interruptsTrace(enable);
}


static int getChannelCount(void)
{
	return (int)hal_cpuGetCount() * (int)trace_channel_count;
}


int trace_start(unsigned int flags, const trace_range_t *ranges, size_t nranges)
{
	trace_range_t kranges[PERF_TRACE_MAX_RANGES];
	unsigned int excludedGroups = flags >> PERF_TRACE_FLAG_EXCLUDE_SHIFT;
	spinlock_ctx_t sc;
	size_t i;
	int ret;

	if ((nranges > (size_t)PERF_TRACE_MAX_RANGES) || ((excludedGroups & ~PERF_TRACE_EVENTS_ALL) != 0U)) {
		return -EINVAL;
	}

	for (i = 0; i < nranges; i++) {
		kranges[i] = ranges[i];
		if ((kranges[i].lo < 0) || (kranges[i].lo > kranges[i].hi)) {
			return -EINVAL;
		}
	}

	hal_spinlockSet(&trace_common.spinlock, &sc);
	if (trace_common.running != 0 || trace_common.stopped != 0 || trace_common.startPending != 0) {
		hal_spinlockClear(&trace_common.spinlock, &sc);
		return -EINPROGRESS;
	}
	trace_common.startPending = 1;
	atomic_store_int(&trace_state.epoch, atomic_load_int(&trace_state.epoch, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
	atomic_store_int(&trace_state.filter, (nranges != 0U) ? 1 : 0, __ATOMIC_RELAXED);
	trace_common.recordedEvents = ~groupsToEvents(excludedGroups);
	hal_memcpy(trace_common.ranges, kranges, nranges * sizeof(kranges[0]));
	trace_common.nranges = nranges;
	hal_spinlockClear(&trace_common.spinlock, &sc);

	ret = markProcessesToTrace();
	if (ret >= 0) {
		ret = _trace_bufferStart();
	}
	if (ret < 0) {
		hal_spinlockSet(&trace_common.spinlock, &sc);
		trace_common.startPending = 0;
		hal_spinlockClear(&trace_common.spinlock, &sc);
		return ret;
	}

	if (_trace_bufferDiscard(0, 0) == -ENOSYS) {
		/* If discarding is unsupported by the buffer backend, ignore the flag */
		flags &= ~PERF_TRACE_FLAG_ROLLING;
	}

	/* Must be set before _emitThreadinfo() as _writeEvent() depends on these */
	trace_common.flags = flags;
	trace_common.startTimestamp = (u64)hal_timerGetUs();
	trace_common.prev = trace_common.startTimestamp;
	trace_common.errorFlags = 0;
	trace_common.eventDelayCount = 0;

	/* Without spinlock - trace is not enabled yet, so there's no concurrent access */
	_emitThreadinfo();

	hal_spinlockSet(&trace_common.spinlock, &sc);
	trace_common.startPending = 0;
	_enableTracing(1);
	hal_spinlockClear(&trace_common.spinlock, &sc);

	return (int)getChannelCount();
}


int trace_read(u8 chan, void *buf, size_t bufsz)
{
	spinlock_ctx_t sc;
	int ret, running;

	hal_spinlockSet(&trace_common.spinlock, &sc);
	running = trace_common.running;
	if (chan < (u8)getChannelCount() && (running != 0 || trace_common.stopped != 0)) {
		ret = _trace_bufferRead(chan, buf, bufsz);
	}
	else {
		ret = -EINVAL;
	}
	hal_spinlockClear(&trace_common.spinlock, &sc);

	return ret;
}


int trace_stop(void)
{
	int ret = EOK, running;
	spinlock_ctx_t sc;

	hal_spinlockSet(&trace_common.spinlock, &sc);
	running = trace_common.running;
	if (trace_common.stopped == 0 && running != 0) {
		_enableTracing(0);
		trace_common.stopped = 1;
		ret = getChannelCount();
	}
	else {
		ret = -EINVAL;
	}
	hal_spinlockClear(&trace_common.spinlock, &sc);

	return ret;
}


int trace_finish(void)
{
	spinlock_ctx_t sc;
	int ret = EOK;
	u8 errorFlags = 0;
	u64 eventDelayCount = 0;
	u64 eventDelayTimestamp = 0;
	u64 startTimestamp = 0;
	u64 stopTimestamp = 0;

	hal_spinlockSet(&trace_common.spinlock, &sc);
	if (trace_common.running != 0 || trace_common.stopped != 0) {
		_enableTracing(0);
		trace_common.stopped = 0;
		eventDelayCount = trace_common.eventDelayCount;
		trace_common.eventDelayCount = 0;

		startTimestamp = trace_common.startTimestamp;
		stopTimestamp = startTimestamp + _getUsFromStart();
		eventDelayTimestamp = startTimestamp + trace_common.eventDelayTsOffset;

		/* read last: _getUsFromStart() above could set an error flag */
		errorFlags = trace_common.errorFlags;
	}
	else {
		ret = -EINVAL;
	}
	hal_spinlockClear(&trace_common.spinlock, &sc);

	if (ret == EOK) {
		if ((errorFlags & TRACE_NON_MONOTONICITY) != 0U) {
			lib_printf("kernel (%s:%d): timer non-monotonicity detected during event gathering\n", __func__, __LINE__);
		}

		if ((errorFlags & TRACE_EVENT_DELAYED) != 0U) {
			lib_printf("kernel (%s:%d): event delay detected %llu times - event receiver couldn't keep up\n", __func__, __LINE__, eventDelayCount);
			lib_printf("kernel (%s:%d): start ts=%lld delay ts=%lld stop ts=%lld\n", __func__, __LINE__, startTimestamp, eventDelayTimestamp, stopTimestamp);
		}

		if ((errorFlags & TRACE_BUFFER_WRITE_ERR) != 0U) {
			lib_printf("kernel (%s:%d): buffer write error detected\n", __func__, __LINE__);
		}

		if ((errorFlags & TRACE_EVENT_DISCARDED) != 0U) {
			lib_printf("kernel (%s:%d): event discard detected\n", __func__, __LINE__);
		}

		ret = _trace_bufferFinish();
	}

	return ret;
}


int _trace_init(vm_map_t *kmap)
{
	trace_common.running = 0;
	trace_common.stopped = 0;
	trace_common.startPending = 0;

	trace_state.recorded = 0;
	trace_state.filter = 0;
	trace_state.epoch = 0;
	trace_common.recordedEvents = 0;
	trace_common.nranges = 0;

	hal_spinlockCreate(&trace_common.spinlock, "trace.spinlock");

	return trace_bufferInit(kmap);
}
