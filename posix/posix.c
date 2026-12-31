/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * POSIX-compatibility module
 *
 * Copyright 2018, 2023, 2026 Phoenix Systems
 * Author: Jan Sikorski, Michal Miroslaw, Aleksander Kaminski, Ziemowit Leszczynski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/hal.h"
#include "include/errno.h"
#include "include/events.h"
#include "include/file.h"
#include "include/ioctl.h"
#include "include/limits.h"
#include "include/posix-fcntl.h"
#include "include/posix-proc.h"
#include "include/posix-wait.h"
#include "include/signal.h"
#include "include/sockdefs.h"

#include "proc/proc.h"

#include "posix_private.h"
#include "lib/lib.h"

#include <phoenix/version.h>

#define MAX_FD_COUNT     1024
#define INITIAL_FD_COUNT 32

/* FIXME: some TRACE calls dereference user output buffers, which can be modified from another thread */
#if 0 /* Debug */
#define TRACE(str, ...) lib_printf("posix %x: " str "\n", proc_current()->process->id, ##__VA_ARGS__)
#else
#define TRACE(str, ...)
#endif

#define POLL_INTERVAL 100000
#define KILL_BATCH    16

#define CREAT_ACCESS_FLAGS (O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_RDONLY | O_RDWR | O_WRONLY | O_NOFOLLOW | O_DIRECTORY)


/* NOTE: socket/port ids are limited to 32-bits, hence possible downcast of oid.id from id_t to unsigned int */


static struct {
	rbtree_t pid;
	lock_t lock;
	id_t fresh;
	char hostname[HOST_NAME_MAX + 1U];
} posix_common;


/*
 * Does not take a reference - the returned pointer stays valid only as long as
 * posix_common.lock is held. Must be called with posix_common.lock held.
 */
static process_info_t *_pinfo_lookup(int pid)
{
	process_info_t pi;

	pi.process = pid;
	return lib_treeof(process_info_t, linkage, lib_rbFind(&posix_common.pid, &pi.linkage));
}


static process_info_t *_pinfo_find(int pid)
{
	process_info_t *r;

	r = _pinfo_lookup(pid);
	if (r != NULL) {
		r->refs++;
	}

	return r;
}


process_info_t *pinfo_find(int pid)
{
	process_info_t *r;

	(void)proc_lockSet(&posix_common.lock);
	r = _pinfo_find(pid);
	(void)proc_lockClear(&posix_common.lock);
	return r;
}


void pinfo_put(process_info_t *p)
{
	(void)proc_lockSet(&posix_common.lock);
	p->refs--;
	if (p->refs != 0) {
		(void)proc_lockClear(&posix_common.lock);
		return;
	}

	lib_rbRemove(&posix_common.pid, &p->linkage);
	(void)proc_lockClear(&posix_common.lock);

	vm_kfree(p->fds);
	(void)proc_lockDone(&p->lock);
	vm_kfree(p);
}


int posix_fileDeref(open_file_t *f)
{
	int err = EOK;
	int close;

	(void)proc_lockSet(&f->lock);
	--f->refs;
	close = (f->refs == 0) ? 1 : 0;
	(void)proc_lockClear(&f->lock);

	if (close != 0) {
		if (f->type == (u8)ftUnixSocket) {
			err = usocket_close(f->sock);
		}
		else {
			err = proc_close(f->oid, f->status);
		}

		(void)proc_lockDone(&f->lock);
		vm_kfree(f);
	}

	return err;
}


static void posix_putUnusedFile(process_info_t *p, int fd)
{
	open_file_t *f;

	(void)proc_lockSet(&p->lock);
	f = p->fds[fd].file;
	p->fds[fd].file = NULL;
	p->fds[fd].flags = 0U;
	(void)proc_lockClear(&p->lock);

	(void)proc_lockDone(&f->lock);
	vm_kfree(f);
}


int posix_getOpenFile(int fd, open_file_t **f)
{
	process_info_t *p;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -ENOSYS;
	}

	(void)proc_lockSet(&p->lock);
	if ((fd < 0) || (fd >= p->fdsz) || !F_IS_OPEN(p, fd)) {
		(void)proc_lockClear(&p->lock);
		pinfo_put(p);
		return -EBADF;
	}

	*f = p->fds[fd].file;

	(void)proc_lockSet(&(*f)->lock);
	(*f)->refs++;
	(void)proc_lockClear(&(*f)->lock);
	(void)proc_lockClear(&p->lock);

	pinfo_put(p);
	return 0;
}


static int _posix_allocfd(process_info_t *p, int fd)
{
	fildes_t *nfds;
	int nfdsz = p->fdsz;

	for (; fd < p->maxfd; ++fd) {
		if (fd >= p->fdsz) {
			while (fd >= nfdsz) {
				nfdsz *= 2;
			}

			if (nfdsz > p->maxfd) {
				/* fd can't be >= p->maxfd, so it's always ok */
				nfdsz = p->maxfd;
			}

			nfds = vm_kmallocObjects((size_t)nfdsz, sizeof(*nfds), 0U);
			if (nfds == NULL) {
				return -1;
			}

			hal_memcpy(nfds, p->fds, (size_t)p->fdsz * sizeof(*nfds));
			hal_memset(nfds + p->fdsz, 0, ((size_t)nfdsz - (size_t)p->fdsz) * sizeof(*nfds));

			vm_kfree(p->fds);

			p->fds = nfds;
			p->fdsz = nfdsz;
		}

		if (p->fds[fd].file == NULL) {
			return fd;
		}
	}

	return -1;
}


/*
 * WARN: Marks file as half-opened (FD_OPENING). Must be published with
 * posix_publishFile() to become a visible fd via F_IS_OPEN().
 */
static int posix_newFile(process_info_t *p, int fd, open_file_t **fp)
{
	open_file_t *f;

	f = vm_kmalloc(sizeof(open_file_t));
	if (f == NULL) {
		return -ENOMEM;
	}

	(void)proc_lockSet(&p->lock);

	fd = _posix_allocfd(p, fd);
	if (fd < 0) {
		(void)proc_lockClear(&p->lock);
		vm_kfree(f);
		return -EMFILE;
	}

	hal_memset(f, 0, sizeof(open_file_t));
	(void)proc_lockInit(&f->lock, &proc_lockAttrDefault, "posix.file");
	f->refs = 1;
	p->fds[fd].file = f;
	p->fds[fd].flags = FD_OPENING;
	(void)proc_lockClear(&p->lock);

	*fp = f;

	return fd;
}


static void _posix_publishFile(process_info_t *p, int fd, unsigned int cloexec)
{
	p->fds[fd].flags = cloexec != 0U ? FD_CLOEXEC : 0U;
}


static void posix_publishFile(process_info_t *p, int fd, unsigned int cloexec)
{
	(void)proc_lockSet(&p->lock);
	_posix_publishFile(p, fd, cloexec);
	(void)proc_lockClear(&p->lock);
}


int _posix_addOpenFile(process_info_t *p, open_file_t *f, unsigned int flags)
{
	int fd = 0;

	fd = _posix_allocfd(p, fd);
	if (fd < 0) {
		return -EMFILE;
	}

	p->fds[fd].file = f;
	p->fds[fd].flags = flags;

	return fd;
}


static int pinfo_cmp(rbnode_t *n1, rbnode_t *n2)
{
	process_info_t *p1 = lib_treeof(process_info_t, linkage, n1);
	process_info_t *p2 = lib_treeof(process_info_t, linkage, n2);

	/* parasoft-suppress-next-line MISRAC2012-DIR_4_1 "Variable pass to lib_treeof will not be NULL, so lib_treeof will not be NULL either" */
	if (p1->process < p2->process) {
		return -1;
	}
	else if (p1->process > p2->process) {
		return 1;
	}
	else {
		return 0;
	}
}


static int posix_truncate(oid_t *oid, off_t length)
{
	msg_t msg;
	int err = -EINVAL;

	if ((oid->port != USOCKET_PORT) && (length >= 0)) {
		hal_memset(&msg, 0, sizeof(msg));
		msg.type = mtTruncate;
		hal_memcpy(&msg.oid, oid, sizeof(oid_t));
		msg.i.io.len = (size_t)length;
		err = proc_send(oid->port, &msg);
	}

	return err;
}


int posix_clone(int ppid)
{
	TRACE("clone(%x)", ppid);

	process_info_t *p, *pp;
	process_t *proc;
	int i, j;
	oid_t console;
	open_file_t *f;

	proc = proc_current()->process;

	p = vm_kmalloc(sizeof(process_info_t));
	if (p == NULL) {
		return -ENOMEM;
	}

	hal_memset(&console, 0, sizeof(console));
	(void)proc_lockInit(&p->lock, &proc_lockAttrDefault, "posix.process");
	p->children = NULL;
	p->zombies = NULL;
	p->wait = NULL;
	p->next = p->prev = NULL;
	p->refs = 1;
	p->exec = 0;
	p->exited = 0;
	p->userTime = 0;
	p->sysTime = 0;
	p->userTimeChildren = 0;
	p->sysTimeChildren = 0;
	p->ctty = 0; /* A child inherits the session but never its controlling terminal */

	pp = pinfo_find(ppid);
	if (pp == NULL) {
		/*
		 * FIXME: a parent reaped before pinfo_find() is indistinguishable
		 * from the root process and from a non-POSIX parent, so the child is
		 * created as a child of init if possible, or parentless, instead of
		 * failing the clone
		 */
		pp = pinfo_find(1);
		ppid = 1;
	}

	if (pp != NULL) {
		TRACE("clone: got parent");

		(void)proc_lockSet(&pp->lock);
		if (atomic_load_uint(&pp->exited, __ATOMIC_RELAXED) != 0U) {
			(void)proc_lockClear(&pp->lock);
			pinfo_put(pp);
			(void)proc_lockDone(&p->lock);
			vm_kfree(p);
			return -ESRCH;
		}
		p->maxfd = pp->maxfd;
		p->fdsz = pp->fdsz;
		p->parent = ppid;
	}
	else {
		p->parent = 0;
		p->maxfd = MAX_FD_COUNT;
		p->fdsz = INITIAL_FD_COUNT;
	}

	p->process = process_getPid(proc);

	p->fds = vm_kmallocObjects((size_t)p->fdsz, sizeof(fildes_t), 0U);
	if (p->fds == NULL) {
		(void)proc_lockDone(&p->lock);
		vm_kfree(p);
		if (pp != NULL) {
			(void)proc_lockClear(&pp->lock);
			pinfo_put(pp);
		}
		return -ENOMEM;
	}

	if (pp != NULL) {
		hal_memcpy(p->fds, pp->fds, (size_t)pp->fdsz * sizeof(fildes_t));

		for (i = 0; i < p->fdsz; ++i) {
			f = p->fds[i].file;
			if (f != NULL) {
				if ((p->fds[i].flags & FD_OPENING) != 0U) {
					/*
					 * The fd was not fully created at the time of copying the fd table
					 * and should not be inherited.
					 */
					p->fds[i].file = NULL;
					p->fds[i].flags = 0U;
				}
				else {
					(void)proc_lockSet(&f->lock);
					++f->refs;
					(void)proc_lockClear(&f->lock);
				}
			}
		}
	}
	else {
		hal_memset(p->fds, 0, (size_t)p->fdsz * sizeof(fildes_t));

		for (i = 0; i < 3; ++i) {
			f = vm_kmalloc(sizeof(open_file_t));
			p->fds[i].file = f;
			if (f == NULL) {
				for (j = 0; j < i; j++) {
					posix_putUnusedFile(p, j);
				}
				(void)proc_lockDone(&p->lock);
				vm_kfree(p->fds);
				vm_kfree(p);
				return -ENOMEM;
			}

			hal_memset(f, 0, sizeof(open_file_t));

			(void)proc_lockInit(&f->lock, &proc_lockAttrDefault, "posix.file");
			f->refs = 1;
			f->offset = 0;
			f->type = (u8)ftTty;
			f->seekable = 0U;
			f->status = (i == 0) ? O_RDONLY : O_WRONLY;
			p->fds[i].flags = 0;
			hal_memcpy(&f->oid, &console, sizeof(oid_t));
		}

		/* The first POSIX process is the leader of its own session and group */
		p->pgid = p->process;
		p->sid = p->process;
	}

	(void)proc_lockSet(&posix_common.lock);
	if (pp != NULL) {
		p->pgid = pp->pgid;
		p->sid = pp->sid;
		LIST_ADD(&pp->children, p);
	}
	(void)lib_rbInsert(&posix_common.pid, &p->linkage);
	(void)proc_lockClear(&posix_common.lock);

	if (pp != NULL) {
		(void)proc_lockClear(&pp->lock);
		pinfo_put(pp);
	}

	return EOK;
}


int posix_exec(void)
{
	TRACE("exec()");

	process_info_t *p;
	int fd;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	atomic_store_uint(&p->exec, 1, __ATOMIC_RELAXED);

	(void)proc_lockSet(&p->lock);
	for (fd = 0; fd < p->fdsz; ++fd) {
		if ((F_IS_OPEN(p, fd)) && ((p->fds[fd].flags & FD_CLOEXEC) != 0U)) {
			(void)posix_fileDeref(p->fds[fd].file);
			p->fds[fd].file = NULL;
			p->fds[fd].flags = 0U;
		}
	}
	(void)proc_lockClear(&p->lock);

	pinfo_put(p);
	return 0;
}


static int posix_exit(process_info_t *p, int code, time_t userTime, time_t sysTime)
{
	int fd;

	p->exitcode = code;

	(void)proc_lockSet(&p->lock);

	/*
	 * Stops a posix_clone() in progress from copying the table below and marks
	 * the process as no longer alive for _posix_procExists()
	 */
	atomic_store_uint(&p->exited, 1, __ATOMIC_RELAXED);

	for (fd = 0; fd < p->fdsz; ++fd) {
		if (p->fds[fd].file != NULL) {
			(void)posix_fileDeref(p->fds[fd].file);
		}
	}

	p->userTime = userTime + p->userTimeChildren;
	p->sysTime = sysTime + p->sysTimeChildren;

	(void)proc_lockClear(&p->lock);

	return 0;
}


static int posix_create(const char *filename, int type, mode_t mode, oid_t dev, oid_t *oid)
{
	TRACE("posix_create(%s, %d)", filename, mode);

	int err;
	oid_t dir;
	char *name, *basename;
	const char *dirname;

	name = lib_strdup(filename);
	if (name == NULL) {
		return -ENOMEM;
	}

	lib_splitname(name, &basename, &dirname);

	do {
		err = proc_lookup(dirname, NULL, &dir);
		if (err < 0) {
			break;
		}

		err = proc_create(dir.port, type, mode, dev, dir, basename, oid);
		if (err < 0) {
			break;
		}

		err = EOK;
	} while (0);

	vm_kfree(name);
	return err;
}

int posix_statvfs(const char *path, int fildes, struct statvfs *buf)
{
	oid_t oid, dev;
	oid_t *oidp, *devp;
	open_file_t *f;
	msg_t msg;
	int err = EOK;

	if ((path == NULL) && (fildes < 0)) {
		return -EBADF;
	}

	if ((path != NULL) && (fildes != -1)) {
		return -EINVAL;
	}

	if (path == NULL) {
		err = posix_getOpenFile(fildes, &f);
		if (err < 0) {
			return err;
		}
		oidp = &f->oid;
		devp = NULL;
	}
	else {
		if (proc_lookup(path, &oid, &dev) < 0) {
			return -ENOENT;
		}
		oidp = &oid;
		devp = &dev;
	}

	/* Detect mountpoint */
	if ((devp != NULL) && (oidp->port != devp->port)) {
		hal_memset(&msg, 0, sizeof(msg));
		msg.type = mtGetAttr;
		hal_memcpy(&msg.oid, oidp, sizeof(*oidp));
		msg.i.attr.type = atMode;

		if ((proc_send(oidp->port, &msg) < 0) || (msg.o.err < 0)) {
			return -EIO;
		}

		if (S_ISDIR((unsigned long long)msg.o.attr.val)) {
			oidp = devp;
		}
	}

	hal_memset(buf, 0, sizeof(*buf));

	hal_memset(&msg, 0, sizeof(msg));
	msg.type = mtStat;
	msg.o.data = buf;
	msg.o.size = sizeof(*buf);

	if (proc_send(oidp->port, &msg) < 0) {
		err = -EIO;
	}
	else {
		err = msg.o.err;
	}

	if (path == NULL) {
		if (err == EOK) {
			err = posix_fileDeref(f);
		}
		else {
			(void)posix_fileDeref(f);
		}
	}

	return err;
}


int posix_open(const char *filename, unsigned int oflag, u8 *ustack)
{
	TRACE("open(%s, %d, %d)", filename, oflag);
	oid_t ln, oid, dev;
	int fd = 0, err = 0, created = 0;
	process_info_t *p;
	open_file_t *f;
	mode_t mode;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	hal_memset(&dev, 0, sizeof(oid_t));

	fd = posix_newFile(p, fd, &f);
	if (fd < 0) {
		pinfo_put(p);
		return fd;
	}

	do {
		if ((oflag & O_CREAT) != 0U) {
			GETFROMSTACK(ustack, mode_t, mode, 2U);
			mode &= ALLPERMS;

			err = posix_create(filename, 1 /* otFile */, mode | S_IFREG, dev, &oid);
			if (err == -EEXIST) {
				if ((oflag & O_EXCL) != 0U) {
					break;
				}

				/*
				 * FIXME: this is race-y as between posix_create and proc_lookup
				 * the existing file might have been removed. The mtCreate message
				 * should probably be able to fail but still provide the existing
				 * file's oid so that we can work with it later when we don't care
				 * if the file was created or not and just want the oid (O_CREAT
				 * without O_EXCL).
				 */
				err = proc_lookup(filename, &ln, &oid);
				if (err < 0) {
					break;
				}
			}
			else if (err < 0) {
				break;
			}
			else {
				created = 1;
				hal_memcpy(&ln, &oid, sizeof(oid_t));
			}
		}
		else {
			err = proc_lookup(filename, &ln, &oid);
			if (err < 0) {
				break;
			}
		}

		if (oid.port == USOCKET_PORT) {
			/*
			 * A descriptor for a socket file would not own the socket, and
			 * close() cannot tell it apart from the owning one: it would run
			 * usocket_close() and destroy a socket that belongs to somebody
			 * else. Refuse it, as Linux does.
			 */
			err = -ENXIO;
			break;
		}

		err = proc_mode(ln, &mode);
		if (err < 0) {
			break;
		}

		switch (mode & S_IFMT) {
			case S_IFIFO:
				f->type = (u8)ftFifo;
				break;

			case S_IFBLK:
				f->type = (u8)ftDevice;
				break;

			case S_IFCHR:
				if (S_ISTTY(mode)) {
					f->type = (u8)ftTty;
				}
				else {
					f->type = (u8)ftDevice;
				}
				break;

			case S_IFDIR:
				f->type = (u8)ftDirectory;
				break;

			case S_IFLNK:
				f->type = (u8)ftLink;
				break;

			/* parasoft-suppress-next-line MISRAC2012-RULE_16_1 MISRAC2012-RULE_16_3 "Intentional fall-through" */
			case S_IFSOCK:
				LIB_ASSERT(!S_ISSOCK(mode), "unix socket with port != USOCKET_PORT");
				/* fall-through */
			case S_IFREG:
			default:
				f->type = (u8)ftRegular;
				break;
		}

		if ((oflag & O_DIRECTORY) != 0U && f->type != (u8)ftDirectory) {
			err = -ENOTDIR;
			break;
		}

		err = proc_open(oid, oflag);
		if (err < 0) {
			break;
		}

		if (err == 0) {
			hal_memcpy(&f->oid, &oid, sizeof(oid));
		}
		else {
			/* multiplexer, e.g. /dev/ptmx */
			f->oid.port = oid.port;
			f->oid.id = (id_t)err;
		}

		hal_memcpy(&f->ln, &ln, sizeof(ln));

		if ((oflag & O_TRUNC) != 0U) {
			(void)posix_truncate(&f->oid, 0);
		}

		f->offset = 0;
		f->seekable = (S_ISSEEK(mode) || f->type == (u8)ftRegular) ? 1U : 0U;
		f->status = oflag & ~CREAT_ACCESS_FLAGS;

		posix_publishFile(p, fd, oflag & O_CLOEXEC);
		pinfo_put(p);

		return fd;
	} while (0);

	if (created != 0) {
		/* file was created in the filesystem - we should unlink it now */
		(void)posix_unlink(filename);
		(void)proc_destroy(oid.port, oid);
	}

	posix_putUnusedFile(p, fd);
	pinfo_put(p);

	return err;
}


int posix_close(int fildes)
{
	TRACE("close(%d)", fildes);
	open_file_t *f;
	process_info_t *p;
	int err = -EBADF;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	(void)proc_lockSet(&p->lock);

	do {
		if ((fildes < 0) || (fildes >= p->fdsz)) {
			break;
		}

		if (!F_IS_OPEN(p, fildes)) {
			break;
		}

		f = p->fds[fildes].file;
		p->fds[fildes].file = NULL;
		p->fds[fildes].flags = 0U;
		(void)proc_lockClear(&p->lock);

		pinfo_put(p);
		return posix_fileDeref(f);
	} while (0);

	(void)proc_lockClear(&p->lock);
	pinfo_put(p);
	return err;
}


ssize_t posix_read(int fildes, void *buf, size_t nbyte, off_t offset)
{
	TRACE("read(%d, %p, %zu, %jd)", fildes, buf, nbyte, (intmax_t)offset);

	open_file_t *f;
	ssize_t rcnt;
	off_t offs = offset;
	unsigned int status;
	int err;

	err = posix_getOpenFile(fildes, &f);
	if (err < 0) {
		return err;
	}

	if ((f->status & O_WRONLY) != 0U) {
		(void)posix_fileDeref(f);
		return -EBADF;
	}

	if (offset >= 0 && f->seekable == 0U) {
		(void)posix_fileDeref(f);
		return -ESPIPE;
	}

	(void)proc_lockSet(&f->lock);
	/* offset < 0 means use current fd offset */
	if (offset < 0) {
		offs = f->offset;
	}
	status = f->status;
	(void)proc_lockClear(&f->lock);

	if (f->type == (u8)ftUnixSocket) {
		/* read() of zero bytes returns zero - it must not block */
		rcnt = (nbyte == 0U) ? 0 : usocket_recvfrom(f->sock, buf, nbyte, 0, NULL, NULL);
	}
	else {
		rcnt = proc_read(f->oid, offs, buf, nbyte, status);
	}

	if ((rcnt > 0) && ((size_t)rcnt > nbyte)) {
		rcnt = (ssize_t)nbyte;
	}

	if (rcnt > 0 && offset < 0 && f->seekable != 0U) {
		(void)proc_lockSet(&f->lock);
		f->offset += rcnt;
		(void)proc_lockClear(&f->lock);
	}

	(void)posix_fileDeref(f);

	return rcnt;
}


static void posix_sigpipe(void)
{
	thread_t *curr = proc_current();

	(void)threads_sigpost(curr->process, curr, SIGPIPE);
}


ssize_t posix_write(int fildes, void *buf, size_t nbyte, off_t offset)
{
	TRACE("write(%d, %p, %zu, %jd)", fildes, buf, nbyte, (intmax_t)offset);

	open_file_t *f;
	ssize_t rcnt;
	off_t offs = offset;
	unsigned int status;
	int err;

	err = posix_getOpenFile(fildes, &f);
	if (err < 0) {
		return err;
	}

	if ((f->status & O_RDONLY) != 0U) {
		(void)posix_fileDeref(f);
		return -EBADF;
	}

	if (offset >= 0 && f->seekable == 0U) {
		(void)posix_fileDeref(f);
		return -ESPIPE;
	}

	(void)proc_lockSet(&f->lock);
	/* offset < 0 means use current fd offset */
	if (offset < 0) {
		offs = f->offset;
		status = f->status;
	}
	else {
		/* don't overwrite the offset in FS when offset is requested */
		status = f->status & ~O_APPEND;
	}
	(void)proc_lockClear(&f->lock);

	if (f->type == (u8)ftUnixSocket) {
		rcnt = usocket_sendto(f->sock, buf, nbyte, 0, NULL, 0);
	}
	else {
		rcnt = proc_write(f->oid, &offs, buf, nbyte, status);

		if (rcnt > 0 && offset < 0 && f->seekable != 0U) {
			(void)proc_lockSet(&f->lock);
			/* only O_APPEND needs the offset reported by the server, raw devices don't report it */
			f->offset = ((status & O_APPEND) != 0U) ? offs : (f->offset + rcnt);
			(void)proc_lockClear(&f->lock);
		}
	}

	if ((rcnt == -EPIPE) && ((f->type == (u8)ftUnixSocket) || (f->type == (u8)ftPipe) || (f->type == (u8)ftFifo) || (f->type == (u8)ftInetSocket))) {
		/*
		 * NOTE: a UNIX socket reports EPIPE in two cases, and both raise SIGPIPE here:
		 * the socket has been shut down for writing, whatever its type, or its peer
		 * will never read again. POSIX requires SIGPIPE only for the second case and
		 * only for SOCK_STREAM and SOCK_SEQPACKET, and permits it for the first one.
		 * A SOCK_DGRAM socket therefore does get SIGPIPE once shut down for writing,
		 * but never for a peer that is gone: usocket_sendto() reports that as
		 * ECONNREFUSED, which POSIX asks for and which EPIPE would turn into a signal.
		 */
		posix_sigpipe();
	}

	(void)posix_fileDeref(f);

	return rcnt;
}


int posix_getOid(int fildes, oid_t *oid)
{
	open_file_t *f;
	int err;

	err = posix_getOpenFile(fildes, &f);
	if (err < 0) {
		return err;
	}

	hal_memcpy(oid, &f->oid, sizeof(oid_t));

	(void)posix_fileDeref(f);

	return EOK;
}


int posix_dup(int fildes)
{
	TRACE("dup(%d)", fildes);

	process_info_t *p;
	int newfd = 0;
	open_file_t *f;
	int err;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	(void)proc_lockSet(&p->lock);

	do {
		if ((fildes < 0) || (fildes >= p->fdsz)) {
			err = -EBADF;
			break;
		}

		if (!F_IS_OPEN(p, fildes)) {
			err = -EBADF;
			break;
		}

		f = p->fds[fildes].file;
		newfd = _posix_allocfd(p, newfd);
		if (newfd < 0) {
			err = -EMFILE;
			break;
		}

		p->fds[newfd].file = f;
		p->fds[newfd].flags = 0;
		(void)proc_lockSet(&f->lock);
		f->refs++;
		(void)proc_lockClear(&f->lock);
		(void)proc_lockClear(&p->lock);
		pinfo_put(p);

		return newfd;
	} while (0);

	(void)proc_lockClear(&p->lock);
	pinfo_put(p);
	return err;
}


static int _posix_dup2(process_info_t *p, int fildes, int fildes2)
{
	open_file_t *f, *f2;
	int nfd2;

	if ((fildes < 0) || (fildes >= p->fdsz)) {
		return -EBADF;
	}

	if ((fildes2 < 0) || (fildes2 >= p->maxfd)) {
		return -EBADF;
	}

	if (!F_IS_OPEN(p, fildes)) {
		return -EBADF;
	}

	if (fildes == fildes2) {
		return fildes2;
	}

	if (fildes2 >= p->fdsz) {
		/* requested fd bigger than current table, resize to match */
		nfd2 = _posix_allocfd(p, fildes2);

		/* sanity check */
		if (nfd2 != fildes2) {
			return -EFAULT;
		}
	}
	else if ((p->fds[fildes2].file != NULL) && ((p->fds[fildes2].flags & FD_OPENING) != 0U)) {
		return -EBUSY;
	}
	else {
		/* Nothing to do */
	}

	f = p->fds[fildes].file;
	f2 = p->fds[fildes2].file;

	if (p->fds[fildes2].file != NULL) {
		p->fds[fildes2].file = NULL;
		(void)posix_fileDeref(f2);
	}

	p->fds[fildes2].file = f;
	p->fds[fildes2].flags = 0;

	(void)proc_lockSet(&f->lock);
	f->refs++;
	(void)proc_lockClear(&f->lock);

	return fildes2;
}


int posix_dup2(int fildes, int fildes2)
{
	TRACE("dup2(%d, %d)", fildes, fildes2);

	process_info_t *p;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	(void)proc_lockSet(&p->lock);
	fildes2 = _posix_dup2(p, fildes, fildes2);
	(void)proc_lockClear(&p->lock);
	pinfo_put(p);

	return fildes2;
}


int posix_pipe(int fildes[2])
{
	TRACE("pipe(%p)", fildes);

	process_info_t *p;
	open_file_t *fi, *fo;
	oid_t oid;
	oid_t pipesrv;
	int res;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	hal_memset(&oid, 0, sizeof(oid));

	res = proc_lookup("/dev/posix/pipes", NULL, &pipesrv);
	if (res < 0) {
		pinfo_put(p);
		return (res == -EINTR) ? res : -ENOSYS;
	}

	res = proc_create(pipesrv.port, pxBufferedPipe, O_RDONLY | O_WRONLY, oid, pipesrv, NULL, &oid);
	if (res < 0) {
		pinfo_put(p);
		return res;
	}

	fo = vm_kmalloc(sizeof(open_file_t));
	if (fo == NULL) {
		(void)proc_destroy(oid.port, oid);
		pinfo_put(p);
		return -ENOMEM;
	}

	fi = vm_kmalloc(sizeof(open_file_t));
	if (fi == NULL) {
		vm_kfree(fo);
		(void)proc_destroy(oid.port, oid);
		pinfo_put(p);
		return -ENOMEM;
	}

	hal_memset(fo, 0, sizeof(open_file_t));
	hal_memset(fi, 0, sizeof(open_file_t));

	(void)proc_lockSet(&p->lock);
	/* FIXME: fildes is user memory, which can be modified by another thread */
	fildes[0] = _posix_allocfd(p, 0);
	if (fildes[0] >= 0) {
		fildes[1] = _posix_allocfd(p, fildes[0] + 1);
	}

	if ((fildes[0] < 0) || (fildes[1] < 0)) {
		(void)proc_lockClear(&p->lock);

		vm_kfree(fo);
		vm_kfree(fi);

		(void)proc_destroy(oid.port, oid);

		pinfo_put(p);
		return -EMFILE;
	}

	p->fds[fildes[0]].flags = p->fds[fildes[1]].flags = 0;

	p->fds[fildes[0]].file = fo;
	(void)proc_lockInit(&fo->lock, &proc_lockAttrDefault, "posix.file");
	hal_memcpy(&fo->oid, &oid, sizeof(oid));
	fo->refs = 1;
	fo->offset = 0;
	fo->type = (u8)ftPipe;
	fo->status = O_RDONLY;
	fo->seekable = 0U;

	p->fds[fildes[1]].file = fi;
	(void)proc_lockInit(&fi->lock, &proc_lockAttrDefault, "posix.file");
	hal_memcpy(&fi->oid, &oid, sizeof(oid));
	fi->refs = 1;
	fi->offset = 0;
	fi->type = (u8)ftPipe;
	fi->status = O_WRONLY;
	fi->seekable = 0U;

	(void)proc_lockClear(&p->lock);
	pinfo_put(p);
	return 0;
}


int posix_mkfifo(const char *pathname, mode_t mode)
{
	TRACE("mkfifo(%s, %x)", pathname, mode);

	oid_t oid, file;
	oid_t pipesrv;
	int ret;

	hal_memset(&oid, 0, sizeof(oid));

	if (proc_lookup("/dev/posix/pipes", NULL, &pipesrv) < 0) {
		return -ENOSYS;
	}

	ret = proc_create(pipesrv.port, pxBufferedPipe, 0U, oid, pipesrv, NULL, &oid);
	if (ret < 0) {
		return ret;
	}

	/* link pipe in posix server */
	ret = proc_link(oid, oid, pathname);
	if (ret < 0) {
		(void)proc_destroy(oid.port, oid);
		return ret;
	}

	/* create pipe in filesystem */
	ret = posix_create(pathname, 2 /* otDev */, mode | S_IFIFO, oid, &file);
	if (ret < 0) {
		(void)proc_unlink(oid, oid, pathname);
		(void)proc_destroy(oid.port, oid);
		return ret;
	}

	return 0;
}


int posix_chmod(const char *pathname, mode_t mode)
{
	TRACE("chmod(%s, %x)", pathname, mode);

	oid_t oid;
	msg_t msg;
	int err;

	if (proc_lookup(pathname, &oid, NULL) < 0) {
		return -ENOENT;
	}

	hal_memset(&msg, 0, sizeof(msg));
	hal_memcpy(&msg.oid, &oid, sizeof(oid));

	msg.type = mtSetAttr;
	msg.i.attr.type = atMode;
	/* parasoft-suppress-next-line MISRAC2012-RULE_10_3-b */
	msg.i.attr.val = mode & ALLPERMS;

	err = proc_send(oid.port, &msg);
	if (err >= 0) {
		err = msg.o.err;
	}

	return (err < 0) ? err : EOK;
}


int posix_link(const char *path1, const char *path2)
{
	TRACE("link(%s, %s)", path1, path2);

	oid_t oid, dev, dir;
	int err;
	char *name, *basename;
	const char *dirname;

	name = lib_strdup(path2);
	if (name == NULL) {
		return -ENOMEM;
	}

	(void)lib_splitname(name, &basename, &dirname);

	do {
		err = proc_lookup(dirname, NULL, &dir);
		if (err < 0) {
			break;
		}

		err = proc_lookup(path1, &oid, &dev);
		if (err < 0) {
			break;
		}

		if (oid.port != dir.port) {
			err = -EXDEV;
			break;
		}

		err = proc_link(dir, oid, basename);
		if (err < 0) {
			break;
		}
		if (dev.port != oid.port) {
			/* Signal link to device */
			/* FIXME: refcount here? */
			err = proc_link(dev, dev, path2);
			if (err < 0) {
				break;
			}
		}

		err = EOK;
	} while (0);

	vm_kfree(name);
	return err;
}


int posix_unlink(const char *pathname)
{
	TRACE("unlink(%s)", pathname);

	oid_t oid, dir;
	int err;
	char *name, *basename;
	const char *dirname;

	name = lib_strdup(pathname);
	if (name == NULL) {
		return -ENOMEM;
	}

	(void)lib_splitname(name, &basename, &dirname);

	do {
		err = proc_lookup(dirname, NULL, &dir);
		if (err < 0) {
			break;
		}

		err = proc_lookup(pathname, NULL, &oid);
		if (err < 0) {
			break;
		}

		err = proc_unlink(dir, oid, basename);
		if (err < 0) {
			break;
		}

		if (dir.port != oid.port) {
			if (oid.port == USOCKET_PORT) {
				(void)usocket_unlink(oid.id);
			}
			else {
				/* Signal unlink to device */
				/* FIXME: refcount here? */
				err = proc_unlink(oid, oid, pathname);
				if (err < 0) {
					break;
				}
			}
		}

		err = EOK;
	} while (0);

	vm_kfree(name);
	return err;
}


int posix_lseek(int fildes, off_t *offset, int whence)
{
	TRACE("seek(%d, %d, %d)", fildes, offset, whence);

	open_file_t *f;
	off_t scnt;
	int err = 0;

	err = posix_getOpenFile(fildes, &f);
	if (err != 0) {
		return err;
	}

	if (f->seekable == 0U) {
		(void)posix_fileDeref(f);
		return -ESPIPE;
	}

	(void)proc_lockSet(&f->lock);
	switch (whence) {
		case SEEK_SET:
			scnt = *offset;
			break;

		case SEEK_CUR:
			scnt = f->offset + *offset;
			break;

		case SEEK_END:
			scnt = proc_size(f->oid);
			if (scnt < 0) {
				err = (int)scnt;
				break;
			}
			scnt += *offset;
			break;

		default:
			scnt = -1;
			break;
	}

	if (scnt >= 0) {
		f->offset = scnt;
	}
	else if (err == 0) {
		err = -EINVAL;
	}
	else {
		LIB_ASSERT(err < 0, "a seekable file shall return its size");
	}

	(void)proc_lockClear(&f->lock);

	(void)posix_fileDeref(f);

	if (err == 0) {
		*offset = scnt;
	}

	return err;
}


int posix_ftruncate(int fildes, off_t length)
{
	TRACE("ftruncate(%d)", fildes);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(fildes, &f);
	if (err >= 0) {
		if ((f->status & O_RDONLY) == 0U) {
			err = posix_truncate(&f->oid, length);
		}
		else {
			err = -EBADF;
		}
		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_fstat(int fd, struct stat *buf)
{
	TRACE("fstat(%d)", fd);

	open_file_t *f;
	msg_t msg;
	int err;
	struct _attrAll attrs;

	err = posix_getOpenFile(fd, &f);
	if (err < 0) {
		return err;
	}

	hal_memset(buf, 0, sizeof(struct stat));
	hal_memset(&msg, 0, sizeof(msg_t));

	buf->st_dev = (dev_t)f->ln.port;
	buf->st_ino = (ino_t)f->ln.id;
	buf->st_rdev = (dev_t)f->oid.port;

	if (f->type == (u8)ftRegular) {
		msg.type = mtGetAttrAll;
		hal_memcpy(&msg.oid, &f->oid, sizeof(oid_t));
		msg.o.data = &attrs;
		msg.o.size = sizeof(attrs);

		do {
			err = proc_send(f->oid.port, &msg);
			if (err < 0) {
				break;
			}

			err = msg.o.err;
			if (err < 0) {
				break;
			}

			err = attrs.mTime.err;
			if (err < 0) {
				break;
			}
			buf->st_mtim.tv_sec = (time_t)attrs.mTime.val;
			buf->st_mtim.tv_nsec = 0;

			err = attrs.aTime.err;
			if (err < 0) {
				break;
			}

			buf->st_atim.tv_sec = (time_t)attrs.aTime.val;
			buf->st_atim.tv_nsec = 0;

			err = attrs.cTime.err;
			if (err < 0) {
				break;
			}
			buf->st_ctim.tv_sec = (time_t)attrs.cTime.val;
			buf->st_ctim.tv_nsec = 0;

			err = attrs.links.err;
			if (err < 0) {
				break;
			}
			buf->st_nlink = (nlink_t)attrs.links.val;

			err = attrs.mode.err;
			if (err < 0) {
				break;
			}
			buf->st_mode = (mode_t)attrs.mode.val;

			err = attrs.uid.err;
			if (err < 0) {
				break;
			}
			buf->st_uid = (uid_t)attrs.uid.val;

			err = attrs.gid.err;
			if (err < 0) {
				break;
			}
			buf->st_gid = (gid_t)attrs.gid.val;

			err = attrs.size.err;
			if (err < 0) {
				break;
			}
			buf->st_size = (off_t)attrs.size.val;

			err = attrs.blocks.err;
			if (err < 0) {
				break;
			}
			buf->st_blocks = (blkcnt_t)attrs.blocks.val;

			err = attrs.ioblock.err;
			if (err < 0) {
				break;
			}
			buf->st_blksize = (blksize_t)attrs.ioblock.val;
		} while (0);
	}
	else {
		switch ((int)f->type) {
			case ftDirectory:
				buf->st_mode = S_IFDIR;
				break;

			case ftPipe:
			case ftFifo:
				buf->st_mode = S_IFIFO;
				break;

			case ftInetSocket:
			case ftUnixSocket:
				buf->st_mode = S_IFSOCK;
				break;

			case ftDevice:
			case ftTty:
				buf->st_mode = S_IFCHR;
				break;

			case ftLink:
				buf->st_mode = S_IFLNK;
				break;

			default:
				buf->st_mode = 0;
				break;
		}

		buf->st_uid = 0;
		buf->st_gid = 0;
		buf->st_size = proc_size(f->oid);
	}

	(void)posix_fileDeref(f);

	return err;
}


int posix_fsync(int fd)
{
	TRACE("fsync(%d)", fd);

	open_file_t *f;
	msg_t msg;
	int err;

	err = posix_getOpenFile(fd, &f);
	if (err < 0) {
		return err;
	}

	hal_memset(&msg, 0, sizeof(msg_t));

	/* FIXME: Replace this hack, pass oid via msg_t root struct */
	msg.type = 0xf52; /* mtSync */

	hal_memcpy(msg.i.raw, &f->oid, sizeof(f->oid));

	err = proc_send(f->oid.port, &msg);

	(void)posix_fileDeref(f);

	return err;
}


static int posix_fcntlDup(int fd, int fd2, int cloexec)
{
	process_info_t *p;
	int err;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	(void)proc_lockSet(&p->lock);
	if ((fd < 0) || (fd >= p->fdsz) || (fd2 < 0) || (fd2 >= p->maxfd)) {
		(void)proc_lockClear(&p->lock);
		pinfo_put(p);
		return -EBADF;
	}

	fd2 = _posix_allocfd(p, fd2);
	/* parasoft-suppress-next-line MISRAC2012-DIR_4_7 "Returned value checked in function (_posix_dup2) */
	err = _posix_dup2(p, fd, fd2);
	if ((err == fd2) && (cloexec != 0)) {
		p->fds[fd2].flags = FD_CLOEXEC;
	}

	(void)proc_lockClear(&p->lock);
	pinfo_put(p);
	return err;
}


static int posix_fcntlSetFd(int fd, unsigned int flags)
{
	process_info_t *p;
	int err = EOK;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -ENOSYS;
	}

	(void)proc_lockSet(&p->lock);
	if ((fd < 0) || (fd >= p->fdsz)) {
		(void)proc_lockClear(&p->lock);
		pinfo_put(p);
		return -EBADF;
	}

	if (F_IS_OPEN(p, fd)) {
		p->fds[fd].flags = flags & FD_CLOEXEC;
	}
	else {
		err = -EBADF;
	}
	(void)proc_lockClear(&p->lock);
	pinfo_put(p);
	return err;
}


static int posix_fcntlGetFd(int fd)
{
	process_info_t *p;
	int err;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -ENOSYS;
	}

	(void)proc_lockSet(&p->lock);
	if ((fd < 0) || (fd >= p->fdsz)) {
		(void)proc_lockClear(&p->lock);
		pinfo_put(p);
		return -EBADF;
	}

	if (F_IS_OPEN(p, fd)) {
		err = (int)p->fds[fd].flags;
	}
	else {
		err = -EBADF;
	}
	(void)proc_lockClear(&p->lock);
	pinfo_put(p);
	return err;
}


static int posix_fcntlSetFl(int fd, unsigned int val)
{
	open_file_t *f;
	int err;
	/* Creation and access mode flags shall be ignored */
	const unsigned int ignorefl = CREAT_ACCESS_FLAGS;

	err = posix_getOpenFile(fd, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_setfl(f->oid.port, val);
				break;
			case ftUnixSocket:
				err = usocket_setfl(f->sock, val);
				break;
			default:
				f->status = (val & ~ignorefl) | (f->status & ignorefl);
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


static int posix_fcntlGetFl(int fd)
{
	open_file_t *f;
	int err;

	err = posix_getOpenFile(fd, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_getfl(f->oid.port);
				break;
			case ftUnixSocket:
				err = usocket_getfl(f->sock);
				break;
			default:
				err = (int)f->status;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_fcntl(int fd, unsigned int cmd, u8 *ustack)
{
	TRACE("fcntl(%d, %u)", fd, cmd);

	int err = -EINVAL, fd2;
	unsigned int arg;

	switch (cmd) {
		case F_DUPFD_CLOEXEC:
		case F_DUPFD:
			GETFROMSTACK(ustack, int, fd2, 2U);
			err = posix_fcntlDup(fd, fd2, (cmd == (unsigned int)F_DUPFD_CLOEXEC) ? 1 : 0);
			break;

		case F_GETFD:
			err = posix_fcntlGetFd(fd);
			break;

		case F_SETFD:
			GETFROMSTACK(ustack, unsigned int, arg, 2U);
			err = posix_fcntlSetFd(fd, arg);
			break;

		case F_GETFL:
			err = posix_fcntlGetFl(fd);
			break;

		case F_SETFL:
			GETFROMSTACK(ustack, unsigned int, arg, 2U);
			err = posix_fcntlSetFl(fd, arg);
			break;

		case F_GETLK:
		case F_SETLK:
		case F_SETLKW:
			/* TODO: implement */
			err = EOK;
			break;
		case F_GETOWN:
		case F_SETOWN:
		default:
			/* Handles any value of 'cmd' not covered by the case labels. */
			break;
	}

	return err;
}


static void ioctl_pack(msg_t *msg, unsigned long request, void *data, size_t size, oid_t *oid)
{
	ioctl_in_t *ioctl = (ioctl_in_t *)msg->i.raw;

	hal_memcpy(&msg->oid, oid, sizeof(*oid));
	msg->type = mtDevCtl;
	msg->i.data = NULL;
	msg->i.size = 0;
	msg->o.data = NULL;
	msg->o.size = 0;

	ioctl->request = request;
	ioctl->size = size;

	if ((request & IOC_INOUT) != 0U) {
		if ((request & IOC_IN) != 0U) {
			if (size <= (sizeof(msg->i.raw) - sizeof(ioctl_in_t))) {
				hal_memcpy(ioctl->data, data, size);
			}
			else {
				msg->i.data = data;
				msg->i.size = size;
			}
		}

		if (((request & IOC_OUT) != 0U) && (size > sizeof(msg->o.raw))) {
			msg->o.data = data;
			msg->o.size = size;
		}
	}
	else if (size > 0U) {
		/* the data is passed by value instead of pointer */
		size = min(size, sizeof(void *));
		hal_memcpy(ioctl->data, &data, size);
	}
	else {
		/* Nothing to do */
	}
}


static int ioctl_processResponse(const msg_t *msg, unsigned long request, void *data, size_t size)
{
	int err;

	err = msg->o.err;

	if (((request & IOC_OUT) != 0U) && (size <= sizeof(msg->o.raw))) {
		hal_memcpy(data, msg->o.raw, size);
	}

	return err;
}


int posix_ioctl(int fildes, unsigned long request, u8 *ustack)
{
	TRACE("ioctl(%d, %d)", fildes, request);

	open_file_t *f;
	int err;
	msg_t msg;
	void *data = NULL;
	size_t size = IOCPARM_LEN(request);
	vm_prot_t prot = 0U;

	err = posix_getOpenFile(fildes, &f);
	if (err == EOK) {
		/* TODO: handle POSIX defined requests */
		if (size > 0U) {
			GETFROMSTACK(ustack, void *, data, 2U);
			/* the actual size of the pointed-to structure: >= IOCPARM_LEN(request) */
			GETFROMSTACK(ustack, size_t, size, 3U);

			if ((request & IOC_INOUT) != 0U) {
				if ((request & IOC_IN) != 0U) {
					prot |= PROT_READ;
				}

				if ((request & IOC_OUT) != 0U) {
					prot |= (size <= sizeof(msg.o.raw)) ? PROT_WRITE : (PROT_READ | PROT_WRITE);
				}

				if (data == NULL) {
					err = -EFAULT;
				}
				else if (vm_mapBelongs(proc_current()->process, data, size, prot) < 0) {
					err = -EFAULT;
				}
				else {
					/* Nothing to do */
				}
			}
		}

		if (err == EOK) {
			ioctl_pack(&msg, request, data, size, &f->oid);

			err = proc_send(f->oid.port, &msg);
			if (err == EOK) {
				err = ioctl_processResponse(&msg, request, data, size);
			}
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_socket(int domain, int type, int protocol)
{
	TRACE("socket(%d, %d, %d)", domain, type, protocol);

	process_info_t *p;
	open_file_t *f;
	usocket_t *sock;
	int err, fd;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	fd = posix_newFile(p, 0, &f);
	if (fd < 0) {
		pinfo_put(p);
		return fd;
	}

	switch (domain) {
		case AF_UNIX:
			err = usocket_socket(domain, (unsigned int)type, protocol, &sock);
			if (err == 0) {
				f->type = ftUnixSocket;
				f->sock = sock;
				f->oid.port = USOCKET_PORT;
				f->oid.id = 0U;
				f->seekable = 0U;
			}
			break;
		case AF_INET:
		case AF_INET6:
		case AF_KEY:
		case AF_PACKET:
			err = inet_socket(domain, type, protocol);
			if (err >= 0) {
				f->type = ftInetSocket;
				f->oid.port = (unsigned int)err;
				f->oid.id = 0U;
				f->seekable = 0U;
			}
			break;
		default:
			err = -EAFNOSUPPORT;
			break;
	}

	if (err < 0) {
		posix_putUnusedFile(p, fd);
		pinfo_put(p);
		return err;
	}

	posix_publishFile(p, fd, (unsigned int)type & SOCK_CLOEXEC);

	pinfo_put(p);
	return fd;
}


int posix_socketpair(int domain, int type, int protocol, int sv[2])
{
	TRACE("socketpair(%d, %d, %d, %p)", domain, type, protocol, sv);

	process_info_t *p;
	open_file_t *f[2];
	usocket_t *s[2];
	unsigned int cloexec;
	int err;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	if (domain != AF_UNIX) {
		pinfo_put(p);
		return -EAFNOSUPPORT;
	}


	/* FIXME: sv is user memory, which can be modified by another thread */
	sv[0] = posix_newFile(p, 0, &f[0]);
	if (sv[0] < 0) {
		pinfo_put(p);
		return sv[0];
	}

	sv[1] = posix_newFile(p, 0, &f[1]);
	if (sv[1] < 0) {
		posix_putUnusedFile(p, sv[0]);
		pinfo_put(p);
		return sv[1];
	}

	err = usocket_socketpair(domain, (unsigned int)type, protocol, s);
	if (err == 0) {
		f[0]->type = ftUnixSocket;
		f[1]->type = ftUnixSocket;
		f[0]->sock = s[0];
		f[1]->sock = s[1];
		f[0]->oid.port = USOCKET_PORT;
		f[1]->oid.port = USOCKET_PORT;
		f[0]->oid.id = 0U;
		f[1]->oid.id = 0U;
		f[0]->seekable = 0U;
		f[1]->seekable = 0U;

		cloexec = (unsigned int)type & SOCK_CLOEXEC;
		(void)proc_lockSet(&p->lock);
		_posix_publishFile(p, sv[0], cloexec);
		_posix_publishFile(p, sv[1], cloexec);
		(void)proc_lockClear(&p->lock);
	}
	else {
		posix_putUnusedFile(p, sv[1]);
		posix_putUnusedFile(p, sv[0]);
	}

	pinfo_put(p);
	return err;
}


int posix_accept4(int socket, struct sockaddr *address, socklen_t *address_len, int flags)
{
	TRACE("accept4(%d, %s, %d)", socket, address == NULL ? NULL : address->sa_data, flags);

	process_info_t *p;
	open_file_t *f, *nf;
	usocket_t *s;
	int err, fd;

	p = pinfo_find(process_getPid(proc_current()->process));
	if (p == NULL) {
		return -1;
	}

	fd = posix_newFile(p, 0, &nf);
	if (fd < 0) {
		pinfo_put(p);
		return fd;
	}

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_accept4(f->oid.port, address, address_len, (unsigned int)flags);
				if (err >= 0) {
					nf->type = ftInetSocket;
					nf->oid.port = (unsigned int)err;
					nf->oid.id = 0U;
					nf->seekable = 0U;
				}
				break;
			case ftUnixSocket:
				err = usocket_accept4(f->sock, address, address_len, (unsigned int)flags, &s);
				if (err == 0) {
					nf->type = ftUnixSocket;
					nf->sock = s;
					nf->oid.port = USOCKET_PORT;
					nf->oid.id = 0U;
					nf->seekable = 0U;
				}
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	if (err < 0) {
		posix_putUnusedFile(p, fd);
		pinfo_put(p);
		return err;
	}

	posix_publishFile(p, fd, (unsigned int)flags & SOCK_CLOEXEC);

	pinfo_put(p);
	return fd;
}


int posix_accept(int socket, struct sockaddr *address, socklen_t *address_len)
{
	return posix_accept4(socket, address, address_len, 0);
}


int posix_bind(int socket, const struct sockaddr *address, socklen_t address_len)
{
	TRACE("bind(%d, %s)", socket, address == NULL ? NULL : address->sa_data);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_bind(f->oid.port, address, address_len);
				break;
			case ftUnixSocket:
				err = usocket_bind(f->sock, address, address_len);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_connect(int socket, const struct sockaddr *address, socklen_t address_len)
{
	TRACE("connect(%d, %s)", socket, address == NULL ? NULL : address->sa_data);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_connect(f->oid.port, address, address_len);
				break;
			case ftUnixSocket:
				err = usocket_connect(f->sock, address, address_len);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_uname(struct utsname *name)
{
	TRACE("uname()");

	(void)hal_strncpy(name->sysname, "Phoenix-RTOS", sizeof(name->sysname) - 1U);
	name->sysname[sizeof(name->sysname) - 1U] = '\0';
	(void)hal_strncpy(name->nodename, posix_common.hostname, sizeof(name->nodename) - 1U);
	name->nodename[sizeof(name->nodename) - 1U] = '\0';
	/* TODO: Use PHOENIX_VER* instead of VERSION_TAGGED/VERSION_BUILD (which are provided
	 * directly via `-D`) once they are properly populated by p-r-project */
	(void)hal_strncpy(name->release, VERSION_TAGGED, sizeof(name->release) - 1U);
	name->release[sizeof(name->release) - 1U] = '\0';
	(void)hal_strncpy(name->version, VERSION_BUILD, sizeof(name->version) - 1U);
	name->version[sizeof(name->version) - 1U] = '\0';
	(void)hal_strncpy(name->machine, TARGET_FAMILY, sizeof(name->machine) - 1U);
	name->machine[sizeof(name->machine) - 1U] = '\0';

	return 0;
}


int posix_gethostname(char *name, size_t namelen)
{
	TRACE("gethostname(%zu)", namelen);

	/* FIXME: verify name length, both for overflow and underflow */
	(void)hal_strncpy(name, posix_common.hostname, namelen);

	return 0;
}


int posix_getpeername(int socket, struct sockaddr *address, socklen_t *address_len)
{
	TRACE("getpeername(%d, %s)", socket, address == NULL ? NULL : address->sa_data);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_getpeername(f->oid.port, address, address_len);
				break;
			case ftUnixSocket:
				err = usocket_getpeername(f->sock, address, address_len);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_getsockname(int socket, struct sockaddr *address, socklen_t *address_len)
{
	TRACE("getsockname(%d, %s)", socket, address == NULL ? NULL : address->sa_data);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_getsockname(f->oid.port, address, address_len);
				break;
			case ftUnixSocket:
				err = usocket_getsockname(f->sock, address, address_len);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_getsockopt(int socket, int level, int optname, void *optval, socklen_t *optlen)
{
	TRACE("getsockopt(%d, %d, %d)", socket, level, optname);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_getsockopt(f->oid.port, level, optname, optval, optlen);
				break;
			case ftUnixSocket:
				err = usocket_getsockopt(f->sock, level, optname, optval, optlen);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_listen(int socket, int backlog)
{
	TRACE("listen(%d, %d)", socket, backlog);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_listen(f->oid.port, backlog);
				break;
			case ftUnixSocket:
				err = usocket_listen(f->sock, backlog);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


ssize_t posix_recvfrom(int socket, void *message, size_t length, int flags, struct sockaddr *src_addr, socklen_t *src_len)
{
	TRACE("recvfrom(%d, %d, %s)", socket, length, src_addr == NULL ? NULL : src_addr->sa_data);

	open_file_t *f;
	ssize_t err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_recvfrom(f->oid.port, message, length, (unsigned int)flags, src_addr, src_len);
				break;
			case ftUnixSocket:
				err = usocket_recvfrom(f->sock, message, length, (unsigned int)flags, src_addr, src_len);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


ssize_t posix_sendto(int socket, const void *message, size_t length, int flags, const struct sockaddr *dest_addr, socklen_t dest_len)
{
	TRACE("sendto(%d, %s, %d, %s)", socket, message, length, dest_addr == NULL ? NULL : dest_addr->sa_data);

	open_file_t *f;
	ssize_t err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_sendto(f->oid.port, message, length, (unsigned int)flags, dest_addr, dest_len);
				break;
			case ftUnixSocket:
				err = usocket_sendto(f->sock, message, length, (unsigned int)flags, dest_addr, dest_len);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	if ((err == -EPIPE) && (((unsigned int)flags & MSG_NOSIGNAL) == 0U)) {
		posix_sigpipe();
	}

	return err;
}


ssize_t posix_recvmsg(int socket, struct msghdr *msg, int flags)
{
	TRACE("recvmsg(%d, %p, %d)", socket, msg, flags);

	open_file_t *f;
	ssize_t err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_recvmsg(f->oid.port, msg, (unsigned int)flags);
				break;
			case ftUnixSocket:
				err = usocket_recvmsg(f->sock, msg, (unsigned int)flags);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


ssize_t posix_sendmsg(int socket, const struct msghdr *msg, int flags)
{
	TRACE("sendmsg(%d, %p, %d)", socket, msg, flags);

	open_file_t *f;
	ssize_t err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_sendmsg(f->oid.port, msg, (unsigned int)flags);
				break;
			case ftUnixSocket:
				err = usocket_sendmsg(f->sock, msg, (unsigned int)flags);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	if ((err == -EPIPE) && (((unsigned int)flags & MSG_NOSIGNAL) == 0U)) {
		posix_sigpipe();
	}

	return err;
}


int posix_shutdown(int socket, int how)
{
	TRACE("shutdown(%d, %d)", socket, how);

	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_shutdown(f->oid.port, how);
				break;
			case ftUnixSocket:
				err = usocket_shutdown(f->sock, how);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_sethostname(const char *name, size_t namelen)
{
	TRACE("sethostname(%zu)", namelen);

	if (namelen > HOST_NAME_MAX) {
		return -EINVAL;
	}

	(void)hal_strncpy(posix_common.hostname, name, namelen);
	posix_common.hostname[namelen] = '\0';

	return 0;
}


int posix_setsockopt(int socket, int level, int optname, const void *optval, socklen_t optlen)
{
	open_file_t *f;
	int err;

	err = posix_getOpenFile(socket, &f);
	if (err == 0) {
		switch ((int)f->type) {
			case ftInetSocket:
				err = inet_setsockopt(f->oid.port, level, optname, optval, optlen);
				break;
			case ftUnixSocket:
				err = usocket_setsockopt(f->sock, level, optname, optval, optlen);
				break;
			default:
				err = -ENOTSOCK;
				break;
		}

		(void)posix_fileDeref(f);
	}

	return err;
}


int posix_futimens(int fildes, const struct timespec *times)
{
	TRACE("futimens(%d)", fildes);

	open_file_t *f;
	msg_t msg;
	int err;
	time_t sec0, sec1, offs;

	if (times == NULL) {
		proc_gettime(&sec0, &offs);
		sec0 = (sec0 + offs) / (1000 * 1000);
		sec1 = sec0;
	}
	else {
		sec1 = times[1].tv_sec;
		sec0 = times[0].tv_sec;
	}

	err = posix_getOpenFile(fildes, &f);
	if (err < 0) {
		return err;
	}

	hal_memset(&msg, 0, sizeof(msg_t));

	msg.type = mtSetAttr;
	hal_memcpy(&msg.oid, &f->oid, sizeof(oid_t));

	msg.i.attr.type = atMTime;
	msg.i.attr.val = (long long)sec1;
	err = proc_send(f->oid.port, &msg);
	if ((err >= 0) && (msg.o.err >= 0)) {
		msg.i.attr.type = atATime;
		msg.i.attr.val = (long long)sec0;
		err = proc_send(f->oid.port, &msg);
	}
	if (err >= 0) {
		err = msg.o.err;
	}

	(void)posix_fileDeref(f);

	return err;
}


static int do_poll_iteration(struct pollfd *fds, nfds_t nfds)
{
	msg_t msg;
	int ready = 0;
	unsigned int i;
	int err;
	open_file_t *f;
	unsigned short events, revents;

	hal_memset(&msg, 0, sizeof(msg));

	msg.type = mtGetAttr;
	msg.i.attr.type = atPollStatus;

	for (i = 0; i < nfds; ++i) {
		if (fds[i].fd < 0) {
			continue;
		}
		events = (unsigned short)fds[i].events;
		revents = (unsigned short)fds[i].revents;

		msg.i.attr.val = (long long)events;

		if (posix_getOpenFile(fds[i].fd, &f) < 0) {
			err = (int)POLLNVAL;
		}
		else {
			if (f->type == (u8)ftUnixSocket) {
				err = usocket_poll(f->sock, events);
			}
			else {
				hal_memcpy(&msg.oid, &f->oid, sizeof(oid_t));
				err = proc_send(msg.oid.port, &msg);
				if (err >= 0) {
					/* FIXME: 8 byte attr assigned to 4 byte err */
					err = (msg.o.err >= 0) ? (int)msg.o.attr.val : msg.o.err;
				}
			}

			(void)posix_fileDeref(f);
		}

		if (err == -EINTR) {
			return err;
		}

		if (err < 0) {
			revents |= POLLHUP;
		}
		else if (err > 0) {
			revents |= (unsigned short)err;
		}
		else {
			/* No action required */
		}

		revents &= ~(~events & (POLLIN | POLLOUT | POLLPRI | POLLRDNORM | POLLWRNORM | POLLRDBAND | POLLWRBAND));

		if (revents != 0U) {
			++ready;
		}

		fds[i].revents = (short)revents;
	}

	return ready;
}


int posix_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms)
{
	unsigned int i, n;
	int ready;
	time_t timeout, now;

	n = 0U;

	for (i = 0U; i < nfds; ++i) {
		fds[i].revents = 0;
		if (fds[i].fd >= 0) {
			++n;
		}
	}

	if (n == 0U) {
		if (timeout_ms > 0) {
			(void)proc_threadSleep(timeout_ms * 1000LL);
		}
		return 0;
	}

	if (timeout_ms >= 0) {
		proc_gettime(&timeout, NULL);
		timeout += (timeout_ms == 0) ? 1 : timeout_ms * 1000LL;
	}
	else {
		timeout = 0;
	}

	ready = do_poll_iteration(fds, nfds);
	while (ready == 0) {
		if (timeout != 0) {
			proc_gettime(&now, NULL);
			if (now > timeout) {
				break;
			}

			now = timeout - now;
			if (now > POLL_INTERVAL) {
				now = POLL_INTERVAL;
			}
		}
		else {
			now = POLL_INTERVAL;
		}

		(void)proc_threadSleep(now);
		ready = do_poll_iteration(fds, nfds);
	}

	return ready;
}


static int posix_killOne(pid_t pid, int tid, int sig)
{
	process_info_t *pinfo;
	process_t *proc;
	thread_t *thr;
	int err;

	pinfo = pinfo_find(pid);
	if (pinfo == NULL) {
		return -ESRCH;
	}

	proc = proc_find(pinfo->process);
	if (proc == NULL) {
		pinfo_put(pinfo);
		return -ESRCH;
	}

	if (tid == 0) {
		err = threads_sigpost(proc, NULL, sig);
	}
	else {
		thr = threads_findThread(tid);
		if (thr == NULL) {
			(void)proc_put(proc);
			pinfo_put(pinfo);
			return -EINVAL;
		}

		if (thr->process == proc) {
			err = threads_sigpost(proc, thr, sig);
		}
		else {
			err = -EINVAL;
		}

		threads_put(thr);
	}
	(void)proc_put(proc);
	pinfo_put(pinfo);

	return err;
}


static int posix_killGroupOrSession(pid_t pgidOrSid, int sig, int isSid)
{
	const process_info_t *pinfo;
	rbnode_t *node;
	pid_t batch[KILL_BATCH];
	pid_t self, last = 0;
	size_t n, i;
	int err = -ESRCH;
	int signalSelf = 0;
	int done = 0;

	self = process_getPid(proc_current()->process);

	(void)proc_lockSet(&posix_common.lock);
	if (pgidOrSid == 0) {
		pinfo = _pinfo_lookup(self);
		if (pinfo != NULL) {
			pgidOrSid = (isSid == 0) ? pinfo->pgid : pinfo->sid;
		}
	}
	(void)proc_lockClear(&posix_common.lock);

	if (pgidOrSid <= 0) {
		/* The caller is not a POSIX process, so it has no group or session */
		return -ESRCH;
	}

	while (done == 0) {
		n = 0;

		(void)proc_lockSet(&posix_common.lock);
		/*
		 * Each pass resumes past the last member handled. A process that
		 * joins or leaves the group could be missed. This is ok for
		 * POSIX - the set is not required to be sampled atomically.
		 */
		for (node = lib_rbMinimum(posix_common.pid.root); node != NULL; node = lib_rbNext(node)) {
			pinfo = lib_treeof(process_info_t, linkage, node);

			if (pinfo->process <= last) {
				continue;
			}

			if (((isSid == 0) ? pinfo->pgid : pinfo->sid) != pgidOrSid) {
				continue;
			}

			err = EOK;
			if (n == (size_t)KILL_BATCH) {
				break;
			}
			batch[n] = pinfo->process;
			n++;
		}
		done = (node == NULL) ? 1 : 0;
		(void)proc_lockClear(&posix_common.lock);

		for (i = 0; i < n; i++) {
			if (batch[i] == self) {
				signalSelf = 1;
			}
			else {
				(void)proc_sigpost(batch[i], sig);
			}
			last = batch[i];
		}
	}

	/*
	 * Signal self outside the lock and last, so that a fatal signal cannot cause
	 * another thread of this process to tear down the process on different CPU.
	 */
	if (signalSelf != 0) {
		(void)proc_sigpost(self, sig);
	}

	return err;
}


static int posix_killGroup(pid_t pgid, int sig)
{
	return posix_killGroupOrSession(pgid, sig, 0);
}


static int posix_killSession(pid_t sid, int sig)
{
	return posix_killGroupOrSession(sid, sig, 1);
}


int posix_tkill(pid_t pid, int tid, int sig)
{
	TRACE("tkill(%p, %d, %d)", pid, tid, sig);

	if ((sig < 0) || (sig >= NSIG_TOTAL)) {
		return -EINVAL;
	}

	if (pid == -1) {
		/*
		 * FIXME: POSIX says we should kill all processes excluding system ones.
		 * For this to work, the userspace init routine must first explicitly
		 * decouple them from the rest.
		 *
		 * For now, kill the current session instead. Note that killpg(1, sig)
		 * lands here too, so process group 1 cannot be signalled by name.
		 */
		return posix_killSession(0, sig);
	}

	if (pid > 0) {
		return posix_killOne(pid, tid, sig);
	}

	return posix_killGroup((pid == 0) ? 0 : -pid, sig);
}


void posix_sigchild(pid_t ppid)
{
	(void)posix_tkill(ppid, 0, SIGCHLD);
}


/* Returns 1 when a process other than exclude matches every non-zero filter. */
static int _posix_procExists(pid_t pid, pid_t pgid, pid_t sid, pid_t exclude, unsigned int flags)
{
	rbnode_t *node;
	const process_info_t *pinfo;

	for (node = lib_rbMinimum(posix_common.pid.root); node != NULL; node = lib_rbNext(node)) {
		pinfo = lib_treeof(process_info_t, linkage, node);

		if (pinfo->process == exclude) {
			continue;
		}

		if (((flags & PROCQ_ALIVE) != 0U) && (atomic_load_uint(&pinfo->exited, __ATOMIC_RELAXED) != 0U)) {
			continue;
		}

		if ((pid != 0) && (pinfo->process != pid)) {
			continue;
		}

		if ((pgid != 0) && (atomic_load_int(&pinfo->pgid, __ATOMIC_RELAXED) != pgid)) {
			continue;
		}

		if ((sid != 0) && (pinfo->sid != sid)) {
			continue;
		}

		return 1;
	}

	return 0;
}


static int _posix_pgroupExists(pid_t pgid, pid_t sid, pid_t exclude)
{
	return _posix_procExists(0, pgid, sid, exclude, 0U);
}


/*
 * Tells whether a process matching the given pid/group/session filters exists.
 * An argument of 0 matches anything, at least one must be non-zero.
 */
int posix_procExists(pid_t pid, pid_t pgid, pid_t sid, unsigned int flags)
{
	int ret;

	if ((pid < 0) || (pgid < 0) || (sid < 0) || ((pid == 0) && (pgid == 0) && (sid == 0))) {
		return -EINVAL;
	}

	if ((flags & ~PROCQ_ALIVE) != 0U) {
		return -EINVAL;
	}

	(void)proc_lockSet(&posix_common.lock);
	ret = _posix_procExists(pid, pgid, sid, 0, flags);
	(void)proc_lockClear(&posix_common.lock);

	return ret;
}


int posix_sessionCtty(pid_t sid, int acquire)
{
	process_info_t *pinfo;
	int err;

	if (sid <= 0) {
		return -EINVAL;
	}

	(void)proc_lockSet(&posix_common.lock);

	pinfo = _pinfo_lookup(sid);
	if ((pinfo == NULL) || (atomic_load_uint(&pinfo->exited, __ATOMIC_RELAXED) != 0U)) {
		/* No such process, or it is a zombie that cannot own anything anymore */
		err = -ESRCH;
	}
	else if (pinfo->sid != pinfo->process) {
		/* Not a session leader, so it cannot have a controlling terminal */
		err = -EPERM;
	}
	else if (acquire == 0) {
		pinfo->ctty = 0;
		err = EOK;
	}
	else if (pinfo->ctty != 0U) {
		/* POSIX: the session already has a controlling terminal */
		err = -EPERM;
	}
	else {
		pinfo->ctty = 1;
		err = EOK;
	}

	(void)proc_lockClear(&posix_common.lock);

	return err;
}


int posix_setpgid(pid_t pid, pid_t pgid)
{
	process_info_t *self, *target;
	pid_t selfPid;
	int err;

	if ((pid < 0) || (pgid < 0)) {
		return -EINVAL;
	}

	selfPid = process_getPid(proc_current()->process);

	if (pid == 0) {
		pid = selfPid;
	}

	if (pgid == 0) {
		pgid = pid;
	}

	(void)proc_lockSet(&posix_common.lock);

	self = _pinfo_lookup(selfPid);
	target = (pid == selfPid) ? self : _pinfo_lookup(pid);

	if ((self == NULL) || (target == NULL)) {
		/* Caller is not a POSIX process, or there is no such process */
		err = -ESRCH;
	}
	else if ((pid != selfPid) && (atomic_load_int(&target->parent, __ATOMIC_RELAXED) != selfPid)) {
		/* POSIX: pid shall name the caller or one of its children */
		err = -ESRCH;
	}
	else if (target->sid == target->process) {
		/* POSIX: a session leader shall not change its process group */
		err = -EPERM;
	}
	else if (target->sid != self->sid) {
		/* POSIX: the child shall be in the same session as the caller */
		err = -EPERM;
	}
	else if ((pid != selfPid) && (atomic_load_uint(&target->exec, __ATOMIC_RELAXED) != 0U)) {
		/*
		 * POSIX: the child shall not have replaced its process image yet.
		 * Does not apply when a process changes its own group.
		 */
		err = -EACCES;
	}
	else if ((pgid != pid) && (_posix_pgroupExists(pgid, self->sid, 0) == 0)) {
		/*
		 * POSIX: an existing group may only be joined within the caller's
		 * session; a new group may only be created under the target's own pid
		 */
		err = -EPERM;
	}
	else {
		atomic_store_int(&target->pgid, pgid, __ATOMIC_RELAXED);
		err = EOK;
	}

	(void)proc_lockClear(&posix_common.lock);

	return err;
}


pid_t posix_getpgid(pid_t pid)
{
	process_info_t *pinfo;
	pid_t res;

	if (pid < 0) {
		return -EINVAL;
	}

	if (pid == 0) {
		pid = process_getPid(proc_current()->process);
	}

	(void)proc_lockSet(&posix_common.lock);
	pinfo = _pinfo_lookup(pid);
	res = (pinfo != NULL) ? pinfo->pgid : -ESRCH;
	(void)proc_lockClear(&posix_common.lock);

	return res;
}


pid_t posix_getsid(pid_t pid)
{
	process_info_t *pinfo;
	pid_t res;

	if (pid < 0) {
		return -ESRCH;
	}

	if (pid == 0) {
		pid = process_getPid(proc_current()->process);
	}

	(void)proc_lockSet(&posix_common.lock);
	pinfo = _pinfo_lookup(pid);
	res = (pinfo != NULL) ? pinfo->sid : -ESRCH;
	(void)proc_lockClear(&posix_common.lock);

	return res;
}


pid_t posix_setsid(void)
{
	process_info_t *pinfo;
	pid_t pid, ret;

	pid = process_getPid(proc_current()->process);

	(void)proc_lockSet(&posix_common.lock);

	pinfo = _pinfo_lookup(pid);
	if (pinfo == NULL) {
		ret = -EPERM;
	}
	else if ((pinfo->pgid == pid) || (_posix_pgroupExists(pid, 0, pid) != 0)) {
		ret = -EPERM;
	}
	else {
		/*
		 * FIXME: the process leaves its old foreground group here, which can
		 * thus end up empty while the terminal still records it, silently
		 * dropping that terminal's job control signals. Fixing it needs the
		 * kernel to be able to reach the terminal a session holds, not just to
		 * know that it holds one.
		 */
		atomic_store_int(&pinfo->pgid, pid, __ATOMIC_RELAXED);
		pinfo->sid = pid;
		/* POSIX: the new session has no controlling terminal */
		pinfo->ctty = 0;
		ret = pid;
	}

	(void)proc_lockClear(&posix_common.lock);

	return ret;
}


/* NOTE: reads pgid without posix_common.lock, so the accesses are relaxed atomics to pair with the stores in setpgid()/setsid(). */
static int waitpid_isWaitValid(pid_t pid, const process_info_t *parent, const process_info_t *child)
{
	pid_t childPgid;

	if (pid == -1) {
		return 1;
	}

	childPgid = atomic_load_int(&child->pgid, __ATOMIC_RELAXED);

	if ((pid == 0) && (childPgid == atomic_load_int(&parent->pgid, __ATOMIC_RELAXED))) {
		return 1;
	}
	if ((pid < 0) && (childPgid == -pid)) {
		return 1;
	}
	return (pid == child->process) ? 1 : 0;
}


int posix_waitpid(pid_t child, int *status, unsigned int options)
{
	process_info_t *pinfo, *c;
	pid_t pid;
	int err = EOK, wnohang = 0;

	if (options != 0U) {
		if ((options & ~((unsigned int)(WNOHANG | WUNTRACED | WCONTINUED))) != 0U) {
			return -EINVAL;
		}

		/* TODO: handle WUNTRACED and WCONTINUED once SIGCONT/SIGSTOP gets implemented */

		wnohang = (options & WNOHANG) != 0U ? 1 : 0;
	}

	pid = process_getPid(proc_current()->process);

	pinfo = pinfo_find(pid);
	LIB_ASSERT_ALWAYS(pinfo != NULL, "pinfo not found, pid: %d", pid);

	(void)proc_lockSet(&pinfo->lock);
	for (;;) {
		/* Do this in the loop in case someone has a bad idea of doing multithreaded waitpid */
		err = -ECHILD;

		if (pinfo->zombies != NULL) {
			c = pinfo->zombies;
			do {
				if (waitpid_isWaitValid(child, pinfo, c) != 0) {
					LIST_REMOVE(&pinfo->zombies, c);
					pinfo->userTimeChildren += c->userTime;
					pinfo->sysTimeChildren += c->sysTime;
					err = c->process;
					if (status != NULL) {
						*status = c->exitcode;
					}
					(void)proc_lockClear(&pinfo->lock);

					pinfo_put(c);
					pinfo_put(pinfo);
					return err;
				}

				c = c->next;
			} while (c != pinfo->zombies);
		}

		if (pinfo->children != NULL) {
			c = pinfo->children;
			do {
				if (waitpid_isWaitValid(child, pinfo, c) != 0) {
					err = EOK;
					break;
				}
				c = c->next;
			} while (c != pinfo->children);
		}

		if ((err < 0) || (wnohang != 0)) {
			break;
		}

		err = proc_lockWait(&pinfo->wait, &pinfo->lock, 0);

		if (err == -EINTR) {
			/* pinfo->lock is clear */
			pinfo_put(pinfo);
			return -EINTR;
		}
		else if (err != 0) {
			/* Should not happen */
			break;
		}
		else {
			/* No action required */
		}
	}
	(void)proc_lockClear(&pinfo->lock);
	pinfo_put(pinfo);

	return err;
}


void posix_died(pid_t pid, int exit, time_t userTime, time_t sysTime)
{
	process_info_t *pinfo, *ppinfo, *init, *cinfo, *zinfo, *zombies;
	int adopted = 1;
	int ppid;

	pinfo = pinfo_find(pid);
	LIB_ASSERT_ALWAYS(pinfo != NULL, "pinfo not found, pid: %d", pid);

	init = pinfo_find(1);
	LIB_ASSERT_ALWAYS(init != NULL, "init not found");

	ppid = atomic_load_int(&pinfo->parent, __ATOMIC_RELAXED);
	ppinfo = pinfo_find(ppid);

	(void)posix_exit(pinfo, exit, userTime, sysTime);

	/* We might not find a parent if it died just now */
	if (ppinfo != NULL) {
		/* Make a zombie, wakeup waitpid */
		(void)proc_lockSet(&ppinfo->lock);
		/* Check if we didn't get adopted by the init in the meantime */
		if ((ppinfo != init) && (LIST_BELONGS(&ppinfo->children, pinfo) != 0)) {
			LIST_REMOVE(&ppinfo->children, pinfo);
			LIST_ADD(&ppinfo->zombies, pinfo);
			if (proc_threadBroadcast(&ppinfo->wait) == 0) {
				/* Signal parent because no one was waiting in waitpid() */
				posix_sigchild(ppid);
			}
			adopted = 0;
		}
		(void)proc_lockClear(&ppinfo->lock);
		pinfo_put(ppinfo);
	}

	(void)proc_lockSet2(&pinfo->lock, &init->lock);
	/* Collect all zombies */
	zombies = pinfo->zombies;
	pinfo->zombies = NULL;

	/* Adopt children */
	while (pinfo->children != NULL) {
		cinfo = pinfo->children;
		LIST_REMOVE(&pinfo->children, cinfo);
		/*
		 * Atomic used - the child's own lock is not held here, and taking it
		 * would nest a third lock inside pinfo->lock and init->lock
		 */
		atomic_store_int(&cinfo->parent, 1, __ATOMIC_RELAXED);
		LIST_ADD(&init->children, cinfo);
	}

	if (adopted != 0) {
		LIB_ASSERT(LIST_BELONGS(&init->children, pinfo) != 0,
				"zombie's neither parent nor init child, pid: %d, ppid: %d", pid,
				atomic_load_int(&pinfo->parent, __ATOMIC_RELAXED));
		/* We were adopted by the init at some point */
		LIST_REMOVE(&init->children, pinfo);
		LIST_ADD(&zombies, pinfo);
	}
	(void)proc_lockClear(&pinfo->lock);
	(void)proc_lockClear(&init->lock);
	pinfo_put(init);

	/* Reap all orphaned zombies */
	while (zombies != NULL) {
		zinfo = zombies;
		LIST_REMOVE(&zombies, zinfo);
		pinfo_put(zinfo);
	}

	pinfo_put(pinfo);
}


int posix_childTimesGet(pid_t pid, time_t *userTime, time_t *sysTime)
{
	process_info_t *pinfo;
	time_t user, sys;

	pinfo = pinfo_find(pid);
	if (pinfo == NULL) {
		return -ESRCH;
	}

	(void)proc_lockSet(&pinfo->lock);
	user = pinfo->userTimeChildren;
	sys = pinfo->sysTimeChildren;
	(void)proc_lockClear(&pinfo->lock);

	*userTime = user;
	*sysTime = sys;

	pinfo_put(pinfo);

	return EOK;
}


pid_t posix_getppid(pid_t pid)
{
	process_info_t *pinfo;
	pid_t ret;

	pinfo = pinfo_find(pid);
	if (pinfo == NULL) {
		return -ESRCH;
	}

	ret = atomic_load_int(&pinfo->parent, __ATOMIC_RELAXED);

	pinfo_put(pinfo);

	return ret;
}


void posix_init(void)
{
	(void)proc_lockInit(&posix_common.lock, &proc_lockAttrDefault, "posix.common");
	lib_rbInit(&posix_common.pid, pinfo_cmp, NULL);
	usocket_init();
	posix_common.fresh = 0;
	hal_memset(posix_common.hostname, 0, sizeof(posix_common.hostname));
}
