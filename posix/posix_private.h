/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Private
 *
 * Copyright 2021, 2026 Phoenix Systems
 * Author: Pawel Pisarczyk, Ziemowit Leszczynski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _PH_POSIX_POSIX_PRIVATE_H_
#define _PH_POSIX_POSIX_PRIVATE_H_

#include "hal/hal.h"
#include "proc/proc.h"
#include "posix.h"
#include "usocket.h"


#define HOST_NAME_MAX 255U


enum { ftRegular,
	ftPipe,
	ftFifo,
	ftInetSocket,
	ftUnixSocket,
	ftTty,
	ftLink,
	ftDevice,
	ftDirectory };


/* FIXME: share with posixsrv */
enum { pxBufferedPipe,
	pxPipe,
	pxPTY };


typedef struct {
	off_t offset;
	usocket_t *sock; /* ftUnixSocket: reference to the socket */
	lock_t lock;
	oid_t ln;
	oid_t oid;
	int refs;
	unsigned int status;
	unsigned int seekable : 1;
	unsigned int type : 7;
} open_file_t;


typedef struct {
	open_file_t *file;
	unsigned int flags;
} fildes_t;


#define FD_OPENING 0x80000000U /* fd is reserved but not yet published to the process */

#define F_IS_OPEN(p, fd) (((p)->fds[(fd)].file != NULL) && (((p)->fds[(fd)].flags & FD_OPENING) == 0U))


typedef struct _process_info_t {
	rbnode_t linkage;
	int process;
	pid_t parent;

	int refs;
	int exitcode;
	unsigned int exec;   /* set to 1 once process successfully called exec/spawn */
	unsigned int exited; /* set to 1 by posix_exit() before teardown; read lock-free via relaxed atomics */

	thread_t *wait;

	/* Protected by lock */
	time_t userTime;         /* user time charged to this process once it died (its own + of reaped children) */
	time_t sysTime;          /* system time charged to this process once it died */
	time_t userTimeChildren; /* accumulates the time of the children this process has reaped */
	time_t sysTimeChildren;

	struct _process_info_t *children;
	struct _process_info_t *zombies;
	struct _process_info_t *next, *prev;

	/* Protected by posix_common.lock */
	pid_t pgid; /* read is lock-free via relaxed atomics */
	pid_t sid;
	unsigned int ctty; /* set to 1 if session holds a ctty; only meaningful for session leader (sid == process) */

	lock_t lock; /* WARN: Must be locked before posix_common.lock */
	int maxfd;
	int fdsz;
	fildes_t *fds;
} process_info_t;


int posix_fileDeref(open_file_t *f);


int posix_getOpenFile(int fd, open_file_t **f);


int _posix_addOpenFile(process_info_t *p, open_file_t *f, unsigned int flags);


process_info_t *pinfo_find(int pid);


void pinfo_put(process_info_t *p);


int inet_accept4(unsigned int socket, struct sockaddr *address, socklen_t *address_len, unsigned int flags);


int inet_bind(unsigned int socket, const struct sockaddr *address, socklen_t address_len);


int inet_connect(unsigned int socket, const struct sockaddr *address, socklen_t address_len);


int inet_getpeername(unsigned int socket, struct sockaddr *address, socklen_t *address_len);


int inet_getsockname(unsigned int socket, struct sockaddr *address, socklen_t *address_len);


int inet_getsockopt(unsigned int socket, int level, int optname, void *optval, socklen_t *optlen);


int inet_listen(unsigned int socket, int backlog);


ssize_t inet_recvfrom(unsigned int socket, void *message, size_t length, unsigned int flags, struct sockaddr *src_addr, socklen_t *src_len);


ssize_t inet_sendto(unsigned int socket, const void *message, size_t length, unsigned int flags, const struct sockaddr *dest_addr, socklen_t dest_len);


ssize_t inet_recvmsg(unsigned int socket, struct msghdr *msg, unsigned int flags);


ssize_t inet_sendmsg(unsigned int socket, const struct msghdr *msg, unsigned int flags);


int inet_socket(int domain, int type, int protocol);


int inet_shutdown(unsigned int socket, int how);


int inet_setsockopt(unsigned int socket, int level, int optname, const void *optval, socklen_t optlen);


int inet_setfl(unsigned int socket, unsigned int flags);


int inet_getfl(unsigned int socket);


#endif
