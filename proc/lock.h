/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Lock definition
 *
 * Copyright 2017 Phoenix Systems
 * Author: Pawel Pisarczyk
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _PH_PROC_LOCK_H_
#define _PH_PROC_LOCK_H_

#include "hal/hal.h"
#include "include/threads.h"


#define LOCK_CONSISTENT      0U
#define LOCK_INCONSISTENT    1U
#define LOCK_NOT_RECOVERABLE 2U


struct _process_t;


typedef struct _lock_t {
	spinlock_t spinlock;         /* Spinlock */

	struct _thread_t *owner;     /* Owner thread */
	struct _thread_t *queue;     /* Waiting threads */
	struct _lock_t *prev, *next; /* Doubly linked list */

	const char *name;
	struct lockAttr attr;
	unsigned int depth; /* Used with recursive locks */

	int epoch; /* Current trace epoch - used for tracking lock name emission */

	unsigned char consistency;
} lock_t;


extern const struct lockAttr proc_lockAttrDefault;


int proc_lockSet(lock_t *lock);


int proc_lockSetTimeoutable(lock_t *lock, time_t timeout);


int proc_lockSet2(lock_t *l1, lock_t *l2);


int proc_lockTry(lock_t *lock);


/* `timeout` - in microseconds, absolute time relative to monotonic clock */
int proc_lockWait(struct _thread_t **queue, lock_t *lock, time_t timeout);


int proc_lockClear(lock_t *lock);


int proc_lockSetInterruptible(lock_t *lock);


int proc_lockInit(lock_t *lock, const struct lockAttr *attr, const char *name);


int proc_lockConsistent(lock_t *lock);


int proc_lockPrioCeiling(lock_t *lock, int prioceiling, int *res);


int proc_lockDone(lock_t *lock);


/* Makes thread tid of process hold the free lock as if it called proc_lockSet() */
int proc_lockSetProxy(lock_t *lock, const struct _process_t *process, int tid);


/*
 * Unlocks on behalf of the current owner without rescheduling. Returns the TID
 * the lock was handed off to, or -1 if it is free now.
 */
int proc_lockRelease(lock_t *lock, int *prevOwner);


/* returns previous epoch */
int _proc_lockSetTraceEpoch(lock_t *lock, int epoch);


#endif
