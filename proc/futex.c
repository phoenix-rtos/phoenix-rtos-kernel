/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Futexes
 *
 * Copyright 2026 Phoenix Systems
 * Author: Adam Greloch
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/hal.h"
#include "include/errno.h"
#include "include/futex.h"
#include "lib/lib.h"
#include "vm/kmalloc.h"
#include "vm/map.h"
#include "threads.h"
#include "futex.h"


#define FUTEX_BUCKETS 8U


/* Lives on the stack of a thread in proc_futexWait() */
typedef struct _futex_waiter_t {
	struct _futex_waiter_t *prev, *next;
	const process_t *process;
	const u32 *uaddr;
	thread_t *queue;
} futex_waiter_t;


/*
 * Kernel side of a lock futex, held on behalf of whoever the futex word names.
 * Exists from the first contention until an unlock finds no waiters. Persistent
 * (robust or priority ceiling) futexes have it whenever locked or not consistent.
 */
typedef struct _futex_pi_t {
	struct _futex_pi_t *prev, *next;
	const process_t *process;
	const u32 *uaddr;
	unsigned int waiters;
	int persistent;
	lock_t lock;
} futex_pi_t;


typedef struct {
	/* Interrupt handlers wake waiters, so it can't be a sleeping lock */
	spinlock_t spinlock;
	futex_waiter_t *waiters;

	/* A sleeping lock, as futex words are accessed under it and may fault */
	lock_t lock;
	futex_pi_t *pis;
} futex_bucket_t;


static struct {
	futex_bucket_t buckets[FUTEX_BUCKETS];
} futex_common;


static futex_bucket_t *futex_bucket(const process_t *process, const u32 *uaddr)
{
	ptr_t h = ((ptr_t)uaddr >> 2) ^ ((ptr_t)process >> 4);
	h ^= h >> 5;
	return &futex_common.buckets[h & (FUTEX_BUCKETS - 1U)];
}


static int futex_validate(const process_t *process, const u32 *uaddr)
{
	if ((uaddr == NULL) || (((ptr_t)uaddr & (sizeof(*uaddr) - 1U)) != 0U)) {
		return -EINVAL;
	}

	if (vm_mapBelongs(process, uaddr, sizeof(*uaddr)) < 0) {
		return -EFAULT;
	}

	return EOK;
}


static u32 futex_load(const u32 *uaddr)
{
	return __atomic_load_n(uaddr, __ATOMIC_ACQUIRE);
}


static int futex_cas(u32 *uaddr, u32 *expected, u32 desired)
{
	return __atomic_compare_exchange_n(uaddr, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 1 : 0;
}


/* While FUTEX_WAITERS is set userspace has no CAS that succeeds, so a store is enough */
static void futex_store(u32 *uaddr, u32 val)
{
	__atomic_store_n(uaddr, val, __ATOMIC_RELEASE);
}


int proc_futexWait(u32 *uaddr, u32 val, time_t timeout, int clock)
{
	process_t *process = proc_current()->process;
	futex_bucket_t *b;
	futex_waiter_t w;
	spinlock_ctx_t sc;
	time_t abstime;
	u32 cur;
	int err;

	err = futex_validate(process, uaddr);
	if (err == EOK) {
		err = proc_clockTimeoutToAbsTime(clock, timeout, &abstime);
	}
	if (err != EOK) {
		return err;
	}

	b = futex_bucket(process, uaddr);
	w.process = process;
	w.uaddr = uaddr;
	w.queue = NULL;

	/* Queue before reading the word, so that a wake following the change can't be missed */
	hal_spinlockSet(&b->spinlock, &sc);
	LIST_ADD(&b->waiters, &w);
	hal_spinlockClear(&b->spinlock, &sc);

	cur = futex_load(uaddr);

	/* proc_futexWake() dequeues the waiter, which clears w.next */
	hal_spinlockSet(&b->spinlock, &sc);
	if ((w.next != NULL) && (cur == val)) {
		err = proc_threadWaitInterruptible(&w.queue, &b->spinlock, abstime, &sc);
	}

	if (w.next == NULL) {
		/* Woken, which wins over a racing timeout or signal */
		err = EOK;
	}
	else {
		LIST_REMOVE(&b->waiters, &w);
		if (cur != val) {
			err = -EAGAIN;
		}
	}
	hal_spinlockClear(&b->spinlock, &sc);

	return err;
}


int proc_futexWake(process_t *process, u32 *uaddr, int n)
{
	futex_bucket_t *b = futex_bucket(process, uaddr);
	futex_waiter_t *w, *next, *last;
	spinlock_ctx_t sc;
	int woken = 0;

	hal_spinlockSet(&b->spinlock, &sc);

	w = b->waiters;
	last = (w != NULL) ? w->prev : NULL;
	while ((w != NULL) && (woken < n)) {
		next = (w != last) ? w->next : NULL;
		if ((w->process == process) && (w->uaddr == uaddr)) {
			LIST_REMOVE(&b->waiters, w);
			(void)proc_threadWakeup(&w->queue);
			woken++;
		}
		w = next;
	}

	hal_spinlockClear(&b->spinlock, &sc);

	return woken;
}


static futex_pi_t *_futex_piFind(futex_bucket_t *b, const process_t *process, const u32 *uaddr)
{
	futex_pi_t *pi = b->pis;

	if (pi != NULL) {
		do {
			if ((pi->process == process) && (pi->uaddr == uaddr)) {
				return pi;
			}
			pi = pi->next;
		} while (pi != b->pis);
	}

	return NULL;
}


static futex_pi_t *futex_piCreate(const process_t *process, const u32 *uaddr, const struct lockAttr *attr, int persistent)
{
	futex_pi_t *pi = vm_kmalloc(sizeof(*pi));

	if (pi != NULL) {
		pi->process = process;
		pi->uaddr = uaddr;
		pi->waiters = 0;
		pi->persistent = persistent;
		(void)proc_lockInit(&pi->lock, attr, "futex");
	}

	return pi;
}


static void futex_piFree(futex_pi_t *pi)
{
	(void)proc_lockDone(&pi->lock);
	vm_kfree(pi);
}


static void _futex_piDestroy(futex_bucket_t *b, futex_pi_t *pi)
{
	LIST_REMOVE(&b->pis, pi);
	futex_piFree(pi);
}


/* Called when the last waiter leaves without the lock */
static void _futex_piAbandon(futex_bucket_t *b, futex_pi_t *pi, u32 *uaddr)
{
	int prevOwner;

	if (pi->persistent == 0) {
		/* Hand the futex back to userspace */
		(void)proc_lockRelease(&pi->lock, &prevOwner);
		futex_store(uaddr, (prevOwner >= 0) ? (u32)prevOwner : 0U);
		_futex_piDestroy(b, pi);
	}
	else if ((pi->lock.owner == NULL) && (pi->lock.consistency == LOCK_CONSISTENT)) {
		futex_store(uaddr, 0U);
		_futex_piDestroy(b, pi);
	}
	else {
		/* No action required */
	}
}


/* Passed by value, sparing a vm_mapBelongs() on every contended lock */
static int futex_attrUnpack(u32 packed, struct lockAttr *attr)
{
	_Static_assert(sizeof(struct lockAttr) == sizeof(u32), "lockAttr must fit a syscall argument");

	hal_memcpy(attr, &packed, sizeof(*attr));
	attr->type = PH_LOCK_NORMAL;

	if ((attr->protocol != PH_LOCK_PROTO_INHERIT) && (attr->protocol != PH_LOCK_PROTO_NOINHERIT) &&
			(attr->protocol != PH_LOCK_PROTO_PRIOCEILING)) {
		return -EINVAL;
	}

	if ((attr->robust != PH_LOCK_STALLED) && (attr->robust != PH_LOCK_ROBUST)) {
		return -EINVAL;
	}

	if (((int)attr->prioceiling < MIN_PRIO) || ((int)attr->prioceiling > MAX_PRIO)) {
		return -EINVAL;
	}

	return EOK;
}


int proc_futexLock(u32 *uaddr, u32 packedAttr, time_t timeout, int clock)
{
	thread_t *current = proc_current();
	process_t *process = current->process;
	u32 tid = (u32)proc_getTid(current), uval, owner;
	struct lockAttr attr;
	futex_bucket_t *b;
	futex_pi_t *pi = NULL;
	time_t abstime = 0;
	int err, persistent, try = (timeout == PH_FUTEX_TRYLOCK) ? 1 : 0;

	err = futex_validate(process, uaddr);
	if (err == EOK) {
		err = futex_attrUnpack(packedAttr, &attr);
	}
	if ((err == EOK) && (try == 0)) {
		err = proc_clockTimeoutToAbsTime(clock, timeout, &abstime);
	}
	if (err != EOK) {
		return err;
	}

	/* Robust and priority ceiling futexes rely on lock_t, which must then own them */
	persistent = ((attr.protocol == PH_LOCK_PROTO_PRIOCEILING) || (attr.robust == PH_LOCK_ROBUST)) ? 1 : 0;

	b = futex_bucket(process, uaddr);
	(void)proc_lockSet(&b->lock);

	for (;;) {
		err = EOK;
		pi = _futex_piFind(b, process, uaddr);
		if (pi != NULL) {
			/* Ownership is decided by pi->lock, the TID in the word may lag behind */
			if (pi->lock.owner == current) {
				err = -EDEADLK;
			}
			break;
		}

		uval = futex_load(uaddr);
		owner = uval & PH_FUTEX_TID_MASK;
		if (owner == tid) {
			err = -EDEADLK;
			break;
		}

		if ((owner == 0U) && (persistent == 0)) {
			if (futex_cas(uaddr, &uval, tid) != 0) {
				break;
			}
			continue;
		}

		if ((owner != 0U) && (try != 0) && (persistent == 0)) {
			err = -EBUSY;
			break;
		}

		/* Pins the owner: its userspace unlock fails and comes here, behind b->lock */
		if ((owner != 0U) && ((uval & PH_FUTEX_WAITERS) == 0U)) {
			if (futex_cas(uaddr, &uval, uval | PH_FUTEX_WAITERS) == 0) {
				continue;
			}
			uval |= PH_FUTEX_WAITERS;
		}

		pi = futex_piCreate(process, uaddr, &attr, persistent);
		if (pi == NULL) {
			err = -ENOMEM;
			break;
		}

		if ((owner != 0U) && (proc_lockSetProxy(&pi->lock, process, (int)owner) != EOK)) {
			/* The owner is gone, which releases its locks as on thread death */
			futex_piFree(pi);
			(void)futex_cas(uaddr, &uval, 0U);
			continue;
		}

		LIST_ADD(&b->pis, pi);
		break;
	}

	if ((err != EOK) || (pi == NULL)) {
		(void)proc_lockClear(&b->lock);
		return err;
	}

	if (persistent != 0) {
		__atomic_store_n(&pi->lock.attr.prioceiling, attr.prioceiling, __ATOMIC_RELAXED);
	}
	pi->waiters++;
	(void)proc_lockClear(&b->lock);

	if (try != 0) {
		err = proc_lockTry(&pi->lock);
	}
	else if (abstime == 0) {
		err = proc_lockSetInterruptible(&pi->lock);
	}
	else {
		err = proc_lockSetTimeoutable(&pi->lock, abstime);
	}

	(void)proc_lockSet(&b->lock);
	pi->waiters--;

	if ((err == EOK) || (err == -EOWNERDEAD)) {
		/*
		 * Kept even without waiters, as contention tends to continue: the unlock
		 * enters the kernel anyway then and drops the state if it is still idle.
		 */
		futex_store(uaddr, tid | PH_FUTEX_WAITERS);
	}
	else if (pi->waiters == 0U) {
		_futex_piAbandon(b, pi, uaddr);
	}
	else {
		/* No action required */
	}

	(void)proc_lockClear(&b->lock);

	return err;
}


int proc_futexUnlock(u32 *uaddr)
{
	thread_t *current = proc_current();
	process_t *process = current->process;
	futex_bucket_t *b;
	futex_pi_t *pi;
	int err, next = -1;

	err = futex_validate(process, uaddr);
	if (err != EOK) {
		return err;
	}

	b = futex_bucket(process, uaddr);
	(void)proc_lockSet(&b->lock);

	pi = _futex_piFind(b, process, uaddr);
	if (pi == NULL) {
		/*
		 * No waiters: the last one left after the userspace unlock failed, a lock
		 * failed with -ENOMEM after pinning the owner, or the word came from the
		 * parent through fork(). Ownership checks are up to userspace.
		 */
		if ((futex_load(uaddr) & PH_FUTEX_TID_MASK) == 0U) {
			err = -EPERM;
		}
		else {
			futex_store(uaddr, 0U);
		}
	}
	else if (pi->lock.owner != current) {
		err = -EPERM;
	}
	else {
		next = proc_lockRelease(&pi->lock, NULL);
		if (next >= 0) {
			futex_store(uaddr, (u32)next | PH_FUTEX_WAITERS);
		}
		else if ((pi->waiters != 0U) || (pi->lock.consistency != LOCK_CONSISTENT)) {
			/* Waiters on their way to pi->lock take it, or it isn't recoverable */
			futex_store(uaddr, PH_FUTEX_WAITERS);
		}
		else {
			futex_store(uaddr, 0U);
			_futex_piDestroy(b, pi);
		}
	}

	(void)proc_lockClear(&b->lock);

	if (next >= 0) {
		(void)hal_cpuReschedule(NULL, NULL);
	}

	return err;
}


int proc_futexCtl(u32 *uaddr, int op)
{
	thread_t *current = proc_current();
	process_t *process = current->process;
	futex_bucket_t *b;
	futex_pi_t *pi;
	int err;

	err = futex_validate(process, uaddr);
	if (err != EOK) {
		return err;
	}

	b = futex_bucket(process, uaddr);
	(void)proc_lockSet(&b->lock);

	pi = _futex_piFind(b, process, uaddr);
	switch (op) {
		case PH_FUTEX_CONSISTENT:
			err = (pi != NULL) ? proc_lockConsistent(&pi->lock) : -EINVAL;
			break;

		case PH_FUTEX_DESTROY:
			if ((pi != NULL) && ((pi->waiters != 0U) || (pi->lock.owner != NULL))) {
				err = -EBUSY;
			}
			else if (pi != NULL) {
				futex_store(uaddr, 0U);
				_futex_piDestroy(b, pi);
			}
			else {
				/* No action required */
			}
			break;

		default:
			err = -EINVAL;
			break;
	}

	(void)proc_lockClear(&b->lock);

	return err;
}


void proc_futexCleanup(process_t *process)
{
	futex_bucket_t *b;
	futex_pi_t *pi, *next;
	unsigned int i;

	for (i = 0; i < FUTEX_BUCKETS; i++) {
		b = &futex_common.buckets[i];
		(void)proc_lockSet(&b->lock);

		pi = b->pis;
		while (pi != NULL) {
			next = (pi->next != b->pis) ? pi->next : NULL;
			if (pi->process == process) {
				LIB_ASSERT(pi->waiters == 0U, "futex waiters outlived their process");
				_futex_piDestroy(b, pi);
			}
			pi = next;
		}

		(void)proc_lockClear(&b->lock);
	}
}


void _futex_init(void)
{
	futex_bucket_t *b;
	unsigned int i;

	for (i = 0; i < FUTEX_BUCKETS; i++) {
		b = &futex_common.buckets[i];
		hal_spinlockCreate(&b->spinlock, "futex.bucket");
		b->waiters = NULL;
		(void)proc_lockInit(&b->lock, &proc_lockAttrDefault, "futex.bucket");
		b->pis = NULL;
	}
}
