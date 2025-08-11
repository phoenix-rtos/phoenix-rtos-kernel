/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Coredump support
 *
 * Copyright 2026 Phoenix Systems
 * Author: Jakub Klimek
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef _COREDUMP_H_
#define _COREDUMP_H_

#include "proc/threads.h"
#include "include/coredump.h"
#include "include/errno.h"


#ifdef COREDUMP_SUPPORT


/* Returns 1 on first crash of this process. Must be called with threads_common.spinlock held. */
int _coredump_threadCrashed(thread_t *thread);


/* Returns 1 if the process crashed and has not yet been released by coredump. */
int coredump_isPending(const process_t *process);


/* Hand over a crashed process holding its last reference. */
int coredump_enqueue(process_t *process);


/* Detach coredump session if process is the active server. Must be called without other threads of process running. */
void _coredump_processDetach(process_t *process);


/* Wait for crashed process to dump and claim it */
int coredump_wait(coredump_general_t *info);


int coredump_info(int type, int id, void *buf, size_t size);


int coredump_map(const void *addr, size_t len, const void **ptr);


/* Release dumped process, optionally unregisters the server */
int coredump_done(int unregister);


void _coredump_init(void);


#else


static inline int _coredump_threadCrashed(thread_t *thread)
{
	return 0;
}


static inline int coredump_isPending(const process_t *process)
{
	return 0;
}


static inline int coredump_enqueue(process_t *process)
{
	return -ENOSYS;
}


static inline void _coredump_processDetach(process_t *process)
{
}


static inline int coredump_wait(coredump_general_t *info)
{
	return -ENOSYS;
}


static inline int coredump_info(int type, int id, void *buf, size_t size)
{
	return -ENOSYS;
}


static inline int coredump_map(const void *addr, size_t len, const void **ptr)
{
	return -ENOSYS;
}


static inline int coredump_done(int unregister)
{
	return -ENOSYS;
}


static inline void _coredump_init(void)
{
}


#endif /* COREDUMP_SUPPORT */


#endif /* _COREDUMP_H_ */
