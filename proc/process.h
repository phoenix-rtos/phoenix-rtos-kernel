/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Processes management
 *
 * Copyright 2012-2015, 2016-2017 Phoenix Systems
 * Copyright 2001, 2006-2007 Pawel Pisarczyk
 * Author: Pawel Pisarczyk, Pawel Kolodziej, Jacek Popko
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _PH_PROC_PROCESS_H_
#define _PH_PROC_PROCESS_H_

#include "hal/hal.h"
#include "include/signal.h"
#include "vm/vm.h"
#include "lock.h"
#include "vm/amap.h"
#include "syspage.h"
#include "lib/lib.h"

#define MAX_PID MAX_ID

/* Process states */
#define PREFORK 0
#define FORKING 1
#define FORKED  2


typedef void (*sigtrampolineFn_t)(void);


#ifdef NOMMU
typedef struct {
	void *vbase;
	void *pbase;
	size_t size;
} reloc_t;
#endif

typedef struct _process_t {
	lock_t lock;

	struct _thread_t *threads;
	struct _thread_t *ghosts;
	struct _thread_t *reaper;
	int refs;

	char *path;
	char **argv;
	char **envp;
	idnode_t idlinkage;

#ifdef NOMMU
	reloc_t reloc[8];
	unsigned int relocsz;
#endif

	vm_map_t map;
	map_entry_t *entries;
	vm_map_t *mapp;
	vm_map_t *imapp;
	pmap_t *pmapp;
	int exit;

	unsigned int coredump : 1;
	unsigned int lazy : 1;
	unsigned int posix : 1;

	/* TODO: Process shall keep information permissions (uid, euid, suid, gid, egid, sgid, umask) */

	/*
	 * What the threads of this process that have already exited ran. The time of the
	 * threads still alive is summed up from them, so that no counter shared by the whole
	 * process has to be written every time one of its threads crosses a mode boundary.
	 */
	time_t cpuTime;
	time_t sysTime;
	time_t userTime;

	struct _port_t *ports;

	idtree_t resources;

	unsigned int sigpend;
	sigtrampolineFn_t sigtrampoline;
	struct sigaction *sigactions; /* indices are offset by 1, as signal 0 is invalid */

	void *got;
	struct _process_tls_template {
		void *tls_base;
		ptr_t *arm_m_tls;
		size_t data_sz;
		size_t self_ptr_offs;
		size_t self_ptr_align;
		size_t alloc_sz;
	} tlsTemplate;
} process_t;


static inline int process_getPid(const process_t *process)
{
	return process->idlinkage.id;
}


void process_getName(const process_t *process, char *buf, size_t sz);


process_t *proc_find(int pid);


int proc_put(process_t *p);


void proc_get(process_t *p);


void proc_kill(process_t *proc);


void proc_reap(void);


int proc_start(startFn_t start, void *arg, const char *path);


int proc_fileSpawn(const char *path, char **argv, char **envp);


int proc_syspageSpawnName(const char *imap, const char *dmap, const char *name, char **argv);


int proc_syspageSpawn(const syspage_prog_t *program, vm_map_t *imap, vm_map_t *map, const char *path, char **argv);


int proc_execve(const char *path, char **argv, char **envp);


int proc_sigpost(int pid, int sig);


int proc_vfork(void);


void proc_vforkedDied(struct _thread_t *thread, int state);


struct _thread_t *proc_vforkParent(const struct _thread_t *thread);


int proc_fork(void);


int proc_release(void);


void proc_exit(int code);


int _process_init(vm_map_t *kmap, vm_object_t *kernel);


void process_dumpException(unsigned int n, exc_context_t *ctx);


/*
 * Initialize thread's TLS structure pointed to by `tls` and acquire resources if necessary.
 * `process` may be NULL, in which case thread will have no TLS.
 */
int process_tlsInit(process_t *process, hal_tls_t *tls);


/* Free resources held by TLS. If `process` is NULL or TLS holds no resources, this is no-op. */
void process_tlsDestroy(process_t *process, hal_tls_t *tls);


#endif
