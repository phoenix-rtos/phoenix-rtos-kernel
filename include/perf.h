/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Performance analysis subsystem
 *
 * Copyright 2025 Phoenix Systems
 * Author: Adam Greloch
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */


#ifndef _PHOENIX_PERF_H_
#define _PHOENIX_PERF_H_


/* clang-format off */
typedef enum { perf_mode_trace, perf_mode_count } perf_mode_t;
typedef enum { trace_channel_meta, trace_channel_event, trace_channel_count } trace_channel_t;
/* clang-format on */


#define PERF_TRACE_FLAG_ROLLING (1U << 0) /* treat event channel as rolling window */


typedef struct {
	int lo; /* lowest pid, inclusive */
	int hi; /* highest pid, inclusive */
} trace_range_t;


#define PERF_TRACE_MAX_RANGES 16

#define PERF_TRACE_EVENTS_IRQ     (1U << 0)
#define PERF_TRACE_EVENTS_SCHED   (1U << 1)
#define PERF_TRACE_EVENTS_SYSCALL (1U << 2)
#define PERF_TRACE_EVENTS_LOCK    (1U << 3)
#define PERF_TRACE_EVENTS_PRIO    (1U << 4)
#define PERF_TRACE_EVENTS_IPC     (1U << 5)
#define PERF_TRACE_EVENTS_ALL     ((1U << 6) - 1U)

#define PERF_TRACE_FLAG_EXCLUDE_SHIFT   8
#define PERF_TRACE_FLAG_EXCLUDE(groups) ((unsigned int)(groups) << PERF_TRACE_FLAG_EXCLUDE_SHIFT)


#endif
