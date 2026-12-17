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

#include "include/errno.h"

#include "trace.h"
#include "perf.h"


int _perf_init(vm_map_t *kmap)
{
	return _trace_init(kmap);
}


int perf_start(perf_mode_t mode, unsigned flags, void *arg, size_t sz)
{
	switch (mode) {
		case perf_mode_trace:
			if (((sz % sizeof(trace_range_t)) != 0U) || ((arg == NULL) && (sz != 0U)) || (((ptr_t)arg % sizeof(int)) != 0U)) {
				return -EINVAL;
			}
			return trace_start(flags, arg, sz / sizeof(trace_range_t));
		default:
			return -ENOSYS;
	}
}


int perf_read(perf_mode_t mode, void *buf, size_t bufsz, int chan)
{
	switch (mode) {
		case perf_mode_trace:
			if (chan < 0 || chan > (int)(u8)-1) {
				return -EINVAL;
			}
			return trace_read((u8)chan, buf, bufsz);
		default:
			return -ENOSYS;
	}
}


int perf_stop(perf_mode_t mode)
{
	switch (mode) {
		case perf_mode_trace:
			return trace_stop();
		default:
			return -ENOSYS;
	}
}


int perf_finish(perf_mode_t mode)
{
	switch (mode) {
		case perf_mode_trace:
			return trace_finish();
		default:
			return -ENOSYS;
	}
}
