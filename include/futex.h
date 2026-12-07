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

#ifndef _PH_FUTEX_H_
#define _PH_FUTEX_H_


/*
 * Lock futex word:
 *
 *    31  30             0
 *   +---+----------------+
 *   | W |   owner TID    |
 *   +---+----------------+
 *
 * TID: owner of the lock, 0 when unlocked.
 * W (PH_FUTEX_WAITERS): threads may sleep in the kernel waiting for the lock.
 */
#define PH_FUTEX_WAITERS  0x80000000U
#define PH_FUTEX_TID_MASK 0x7fffffffU

/* phFutexLock() timeout that fails with -EBUSY instead of waiting */
#define PH_FUTEX_TRYLOCK (-1)

/* phFutexWake() count flag to wake every waiter */
#define PH_FUTEX_WAKE_ALL 0x7fffffff

/* phFutexCtl() operations */
#define PH_FUTEX_CONSISTENT 0
#define PH_FUTEX_DESTROY    1


#endif
