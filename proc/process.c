/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Processes management
 *
 * Copyright 2012-2015, 2017, 2018 Phoenix Systems
 * Copyright 2001, 2006-2007 Pawel Pisarczyk
 * Author: Pawel Pisarczyk, Pawel Kolodziej, Pawel Krezolek, Aleksander Kaminski, Jan Sikorski, Krystian Wasik
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/hal.h"
#include "hal/elf.h"
#include "include/errno.h"
#include "include/signal.h"
#include "include/syscalls.h"
#include "coredump/coredump.h"
#include "vm/vm.h"
#include "lib/lib.h"
#include "posix/posix.h"
#include "process.h"
#include "threads.h"
#include "elf.h"
#include "resource.h"
#include "name.h"
#include "msg.h"
#include "ports.h"
#include "userintr.h"
#include "perf/trace-events.h"

typedef struct _process_spawn_t {
	spinlock_t sl;
	thread_t *wq;
	volatile int state;
	thread_t *parent;

	vm_object_t *object;
	off_t offset;
	size_t size;
	vm_map_t *map;
	vm_map_t *imap;
	const syspage_prog_t *prog;

	char **argv;
	char **envp;
} process_spawn_t;


/* Structure for holding TLS info read from ELF file */
typedef struct {
	ptr_t p_addr;
	size_t p_filesz;
	size_t p_memsz;
	size_t p_align;
	ptr_t arm_m_tls;
} process_tlsInfo_t;


static struct {
	vm_map_t *kmap;
	vm_object_t *kernel;
	process_t *first;
	size_t stacksz;
	lock_t lock;
	idtree_t id;
	int idcounter;
	int idwrapped;
} process_common;


process_t *proc_find(int pid)
{
	process_t *p;

	(void)proc_lockSet(&process_common.lock);
	p = lib_treeof(process_t, idlinkage, lib_idtreeFind(&process_common.id, pid));
	if (p != NULL) {
		p->refs++;
	}
	(void)proc_lockClear(&process_common.lock);

	return p;
}


/* Note: cleanup can be called twice for coredumped process. */
static void process_cleanup(process_t *p)
{
	_coredump_processDetach(p);

	if (p->posix != 0U) {
		posix_died(process_getPid(p), p->exit, p->userTime, p->sysTime);
		p->posix = 0; /* avoid multiple posix_died calls */
	}
	proc_resourcesDestroy(p);
	proc_portsDestroy(p);
}


static void process_destroy(process_t *p)
{
	thread_t *ghost;
	vm_map_t *mapp, *imapp;

	trace_eventProcessKill(p);

	/* vfork cleanup deferred from thread_destroy() while the process was kept for coredump */
	ghost = p->ghosts;
	if (ghost != NULL) {
		do {
			if (ghost->execdata != NULL) {
				ghost->kstack = ghost->execkstack;
				proc_vforkedDied(ghost, FORKED);
			}
			ghost = ghost->procnext;
		} while (ghost != p->ghosts);
	}

	mapp = p->mapp;
	imapp = p->imapp;

	proc_changeMap(p, NULL, NULL, NULL);

	if (mapp != NULL) {
		vm_mapDestroy(p, mapp);
	}

	if (imapp != NULL) {
		vm_mapDestroy(p, imapp);
	}

	(void)proc_lockDone(&p->lock);

	while ((ghost = p->ghosts) != NULL) {
		LIST_REMOVE_EX(&p->ghosts, ghost, procnext, procprev);
		if (ghost->kstack != NULL) {
			vm_kfree(ghost->kstack);
		}
		vm_kfree(ghost);
	}

	vm_kfree(p->sigactions);
	vm_kfree(p->path);
	vm_kfree(p->argv);
	vm_kfree(p->envp);
	vm_kfree(p);
}


static void process_crashedGhostsReap(process_t *p)
{
	thread_t *ghost = p->ghosts;
	thread_t *last, *next;
	int done;

	if (ghost == NULL) {
		return;
	}

	last = ghost->procprev;
	do {
		next = ghost->procnext;
		done = (ghost == last) ? 1 : 0;
		/* Free ghosts of threads that ended before the crash */
		if (ghost->kstack == NULL) {
			LIST_REMOVE_EX(&p->ghosts, ghost, procnext, procprev);
			vm_kfree(ghost);
		}
		ghost = next;
	} while (done == 0);
}


int proc_put(process_t *p)
{
	int remaining;

	(void)proc_lockSet(&process_common.lock);
	if ((p->refs == 1) && (coredump_isPending(p) != 0)) {
		(void)proc_lockClear(&process_common.lock);

		/* No threads left - release everything but memory before waiting for the dump */
		process_cleanup(p);
		process_crashedGhostsReap(p);

		if (coredump_enqueue(p) == EOK) {
			return 1;
		}

		(void)proc_lockSet(&process_common.lock);
	}
	remaining = --p->refs;
	LIB_ASSERT(remaining >= 0, "pid: %d, refcnt became negative", process_getPid(p));
	if (remaining <= 0) {
		lib_idtreeRemove(&process_common.id, &p->idlinkage);
	}
	(void)proc_lockClear(&process_common.lock);

	if (remaining <= 0) {
		process_cleanup(p);
		process_destroy(p);
	}

	return remaining;
}


void proc_get(process_t *p)
{
	(void)proc_lockSet(&process_common.lock);
	LIB_ASSERT(p->refs > 0, "pid: %d, got reference on process with zero references",
			process_getPid(p));
	++p->refs;
	(void)proc_lockClear(&process_common.lock);
}


static int _process_allocId(process_t *process)
{
	int id;

	id = lib_idtreeAlloc(&process_common.id, &process->idlinkage, process_common.idcounter);
	if (id < 0) {
		/* Try from the start */
		process_common.idcounter = 1;
		process_common.idwrapped = 1;
		id = lib_idtreeAlloc(&process_common.id, &process->idlinkage, process_common.idcounter);
	}

	if (id >= 0) {
		if (process_common.idcounter == (int)MAX_PID) {
			process_common.idcounter = 1;
			process_common.idwrapped = 1;
		}
		else {
			process_common.idcounter++;
		}
	}

	return id;
}


static int process_alloc(process_t *process)
{
	int id, wrapped, first = -1;

	for (;;) {
		(void)proc_lockSet(&process_common.lock);
		id = _process_allocId(process);
		wrapped = process_common.idwrapped;
		(void)proc_lockClear(&process_common.lock);

		if (id < 0) {
			return -EAGAIN;
		}

		/*
		 * If ID has wrapped, ensure the ID is not taken by a zombie PID,
		 * PGID or SID (they have independent lifetimes).
		 */
		if ((wrapped == 0) || (posix_idTaken(id) == 0)) {
			return id;
		}

		(void)proc_lockSet(&process_common.lock);
		lib_idtreeRemove(&process_common.id, &process->idlinkage);
		(void)proc_lockClear(&process_common.lock);

		if (id == first) {
			return -EAGAIN;
		}

		if (first < 0) {
			first = id;
		}
	}
}


int proc_start(startFn_t start, void *arg, const char *path)
{
	int err = EOK;
	process_t *process;
	process = vm_kmalloc(sizeof(process_t));
	if (process == NULL) {
		return -ENOMEM;
	}

#ifdef NOMMU
	process->entries = NULL;
	hal_memset(process->reloc, 0, sizeof(process->reloc));
#endif

	process->path = NULL;

	if (path != NULL) {
		process->path = lib_strdup(path);
		if (process->path == NULL) {
			vm_kfree(process);
			return -ENOMEM;
		}
	}

	process->argv = NULL;
	process->envp = NULL;
	process->threads = NULL;
	process->ghosts = NULL;
	process->reaper = NULL;
	process->refs = 1;
	process->exit = 0;
	process->coredump = 0;

	(void)proc_lockInit(&process->lock, &proc_lockAttrDefault, "process");

	process->cpuTime = 0;
	process->sysTime = 0;
	process->userTime = 0;
	process->ports = NULL;

	process->sigpend = 0;
	process->sigactions = NULL;
	hal_memset(&process->tlsTemplate, 0, sizeof(process->tlsTemplate));
#ifndef NOMMU
	process->lazy = 0;
#else
	process->lazy = 1;
#endif

	process->posix = 0;

	proc_changeMap(process, NULL, NULL, NULL);

	/* Initialize resources tree for mutex and cond handles */
	_resource_init(process);
	err = process_alloc(process);
	if (err < 0) {
		(void)proc_lockDone(&process->lock);
		vm_kfree(process->path);
		vm_kfree(process);
		return err;
	}

	err = proc_threadCreate(process, start, NULL, PH_PRIO_DEFAULT, SIZE_KSTACK, NULL, 0, 0, (void *)arg);
	if (err < 0) {
		(void)proc_put(process);
		return err;
	}

	return process_getPid(process);
}


void process_dumpException(unsigned int n, exc_context_t *ctx)
{
	thread_t *thread;
	process_t *process;
	userintr_t *intr;
	char buff[SIZE_CTXDUMP];
	int len;

	hal_exceptionsDumpContext(buff, ctx, n);
	hal_consolePrint(ATTR_BOLD, buff);

	(void)posix_write(2, buff, hal_strlen(buff), -1);
	(void)posix_write(2, "\n", 1, -1);

	/* use proc_current() as late as possible - to be able to print exceptions in scheduler */
	thread = proc_current();
	process = thread->process;

	intr = userintr_active();

	if (intr != NULL) {
		len = lib_sprintf(buff, "in interrupt (%u) handler of process \"%s\" (PID: %u)\n", intr->handler.n, intr->process->path, process_getPid(intr->process));
	}
	else if (process == NULL) {
		len = lib_sprintf(buff, "in kernel thread %lu\n", proc_getTid(thread));
	}
	else {
		len = lib_sprintf(buff, "in thread %lu, process \"%s\" (PID: %u)\n", proc_getTid(thread), process->path, process_getPid(process));
	}

	(void)posix_write(2, buff, (size_t)len, -1);
}


static void process_exception(unsigned int n, exc_context_t *ctx)
{
	thread_t *thread = proc_current();

	process_dumpException(n, ctx);

	LIB_ASSERT_ALWAYS(hal_exceptionSupervisorMode(ctx) == 0, "exception in kernel");

	/* No exception to signal mapping (yet) - report as killed */
	proc_crash(thread, SIGKILL);

	/* Don't allow current thread to return to the userspace,
	 * it will crash anyway. */
	thread->exit = THREAD_END_NOW;

	(void)hal_cpuReschedule(NULL, NULL);
}


static void process_illegal(unsigned int n, exc_context_t *ctx)
{
	thread_t *thread = proc_current();
	process_t *process = thread->process;

	LIB_ASSERT_ALWAYS(process != NULL, "exception in kernel");

	/*
	 * FIXME: In case signal is ignored or blocked, the process should be terminated
	 * to avoid exception dump loop. In case it is handled, we should provide a mechanism
	 * to force delivery of this signal before another pending ones.
	 */
	(void)threads_sigpost(process, thread, SIGILL);

	if (thread->exit != 0U) {
		proc_threadEnd();
	}
}


static int process_tlsAssign(process_t *process, const process_tlsInfo_t *info)
{
	size_t selfPtrAlign, selfPtrOffs, totalSize, allocSz;

	if (info->p_memsz == 0U) {
		/* No TLS requested */
		hal_memset(&process->tlsTemplate, 0, sizeof(process->tlsTemplate));
		return EOK;
	}

	if (info->p_filesz != 0U) {
		if (info->p_addr == 0U) {
			/* TLS data is of nonzero size, but pointer to it not given - file is erroneous */
			return -ENOEXEC;
		}

		/* Ensure the base pointer is within process' address space */
		if (vm_mapBelongs(process, (void *)info->p_addr, info->p_filesz, PROT_READ) < 0) {
			return -EFAULT;
		}
	}

	if (info->p_align > SIZE_PAGE) {
		/* We cannot ensure alignment bigger than size of 1 page, treat it as format error */
		return -ENOEXEC;
	}

	/* This check passes for p_align == 0, which is intended (0 means no alignment requirements) */
	if ((info->p_align & (info->p_align - 1U)) != 0U) {
		return -ENOEXEC;
	}

	/* At the end of TLS there must be a pointer to itself */
	selfPtrAlign = max(info->p_align, sizeof(ptr_t));
	if (__builtin_add_overflow(info->p_memsz, selfPtrAlign - 1U, &selfPtrOffs)) {
		return -EINVAL;
	}

	selfPtrOffs &= ~(selfPtrAlign - 1U);
	if (__builtin_add_overflow(selfPtrOffs, sizeof(ptr_t), &totalSize)) {
		return -EINVAL;
	}

	allocSz = round_page(totalSize);
	if (allocSz == SIZE_MAX) {
		return -EINVAL;
	}

#if HAL_TLS_ARM_M
	if (info->arm_m_tls == 0U) {
		/* TLS requested but armtls section not found */
		return -ENOEXEC;
	}

	if ((vm_mapBelongs(process, (ptr_t *)info->arm_m_tls, sizeof(ptr_t), PROT_WRITE) < 0)) {
		return -EFAULT;
	}
#endif

	process->tlsTemplate.tls_base = (void *)info->p_addr;
	process->tlsTemplate.arm_m_tls = (ptr_t *)info->arm_m_tls;
	process->tlsTemplate.data_sz = info->p_filesz;
	process->tlsTemplate.self_ptr_offs = selfPtrOffs;
	process->tlsTemplate.self_ptr_align = selfPtrAlign;
	process->tlsTemplate.alloc_sz = allocSz;
	return EOK;
}


int process_tlsInit(process_t *process, hal_tls_t *tls)
{
	char *base;
	struct _process_tls_template *source = (process == NULL) ? NULL : &process->tlsTemplate;
	size_t controlBlockSize;

	if ((source == NULL) || (source->alloc_sz == 0U)) {
		hal_memset(tls, 0, sizeof(*tls));
		return EOK;
	}

	base = vm_mmap(process->mapp, NULL, NULL, source->alloc_sz, PROT_READ | PROT_WRITE | PROT_USER, NULL, 0, MAP_NONE);
	if (base == NULL) {
		return -ENOMEM;
	}

	tls->base = base;
	tls->arm_m_tls = source->arm_m_tls;
	tls->alloc_sz = source->alloc_sz;
	if (source->tls_base != NULL) {
		hal_memcpy(base, (void *)source->tls_base, source->data_sz);
	}

	/* Zero out to the end of allocated memory (not just .tbss) to avoid kernel memory content leaks */
	hal_memset(base + source->data_sz, 0, tls->alloc_sz - source->data_sz);
#if HAL_TLS_VARIANT == 1
	/*
	 * In TLS variant 1 the control block is supposed to be placed at the start of TLS memory.
	 * For simplicity of implementation across platforms, our OS always puts the control block at the end.
	 * To fix this discrepancy, we subtract from the TLS pointer so that the pointer is what the compiler expects.
	 * */
	controlBlockSize = (HAL_TLS_TCBSZ + source->self_ptr_align - 1U) & ~(source->self_ptr_align - 1U);
	tls->tp = (ptr_t)(base - controlBlockSize);
#elif HAL_TLS_VARIANT == 2
	(void)controlBlockSize;
	tls->tp = (ptr_t)(base + source->self_ptr_offs);
#else
#error "Unknown TLS variant"
#endif

	*(ptr_t *)(base + source->self_ptr_offs) = (ptr_t)(base + source->self_ptr_offs);
	return EOK;
}


void process_tlsDestroy(process_t *process, hal_tls_t *tls)
{
	if ((process == NULL) || (tls->alloc_sz == 0U)) {
		return;
	}

	(void)vm_munmap(process->mapp, tls->base, tls->alloc_sz);
}


static int process_isPtrValid(void *mapStart, size_t mapSize, void *ptrStart, size_t ptrSize)
{
	void *mapEnd = ((char *)mapStart) + mapSize;
	void *ptrEnd = ((char *)ptrStart) + ptrSize;

	/* clang-format off */
	return ((ptrSize == 0U) ||
		(((ptr_t)ptrEnd > (ptr_t)mapStart) && ((ptr_t)ptrEnd <= (ptr_t)mapEnd) &&
		((ptr_t)ptrStart >= (ptr_t)mapStart) && ((ptr_t)ptrStart < (ptr_t)ptrEnd))) ?
		1 : 0;
	/* clang-format on */
}


/* Ensure kernel won't make a bad access on a malformed elf during load. */
static int process_validateElf32(void *iehdr, size_t size)
{
	Elf32_Ehdr *ehdr = iehdr;
	Elf32_Phdr *phdr;
	Elf32_Shdr *shdr, *shstrshdr;
	char *snameTab;
	size_t memsz, filesz, misalign;
	unsigned int i;
	off_t offs;
	int ptrIsValid;

	if (size < sizeof(*ehdr)) {
		return -ENOEXEC;
	}

	/* Validate header. */
	ptrIsValid = process_isPtrValid(iehdr, size, ehdr->e_ident, 4);
	/* clang-format off */
	if (((ptrIsValid == 0) || (hal_strncmp((char *)ehdr->e_ident, "\177" "ELF", 4) != 0)) || (ehdr->e_shnum == 0U)) {
		return -ENOEXEC;
	}
	/* clang-format on */

	phdr = (void *)ehdr + ehdr->e_phoff;
	if (process_isPtrValid(iehdr, size, phdr, sizeof(*phdr) * ehdr->e_phnum) == 0) {
		return -ENOEXEC;
	}
	for (i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_type != PT_LOAD) {
			if (process_isPtrValid(iehdr, size, ((char *)ehdr) + phdr[i].p_offset, phdr[i].p_filesz) == 0) {
				return -ENOEXEC;
			}
			continue;
		}

		offs = (off_t)(Elf32_Off)(phdr[i].p_offset & ~(phdr[i].p_align - 1U));
		misalign = (size_t)phdr[i].p_offset & ((size_t)phdr[i].p_align - 1U);
		filesz = (phdr[i].p_filesz != 0U) ? ((size_t)phdr[i].p_filesz + misalign) : 0;
		memsz = phdr[i].p_memsz + misalign;
		if ((offs >= (off_t)size) || (memsz < filesz)) {
			return -ENOEXEC;
		}
	}

	shdr = (void *)((char *)ehdr + ehdr->e_shoff);
	if (process_isPtrValid(iehdr, size, shdr, sizeof(*shdr) * ehdr->e_shnum) == 0) {
		return -ENOEXEC;
	}

	shstrshdr = shdr + ehdr->e_shstrndx;
	if (process_isPtrValid(iehdr, size, shstrshdr, sizeof(*shstrshdr)) == 0) {
		return -ENOEXEC;
	}
	snameTab = (char *)ehdr + shstrshdr->sh_offset;
	if (process_isPtrValid(iehdr, size, snameTab, shstrshdr->sh_size) == 0) {
		return -ENOEXEC;
	}
	/* Strings must end with NULL character. */
	if ((shstrshdr->sh_size != 0U) && (snameTab[shstrshdr->sh_size - 1U] != '\0')) {
		return -ENOEXEC;
	}

	for (i = 0; i < ehdr->e_shnum; i++) {
		ptrIsValid = process_isPtrValid(iehdr, size, ((char *)ehdr) + shdr[i].sh_offset, shdr[i].sh_size);
		if (((shdr[i].sh_type != SHT_NOBITS) && (ptrIsValid == 0)) || (shdr[i].sh_name >= shstrshdr->sh_size)) {
			return -ENOEXEC;
		}
	}

	return 0;
}


#ifndef NOMMU


static int process_validateElf64(void *iehdr, size_t size)
{
	Elf64_Ehdr *ehdr = iehdr;
	Elf64_Phdr *phdr;
	Elf64_Shdr *shdr, *shstrshdr;
	char *snameTab;
	size_t memsz, filesz, misalign;
	unsigned int i;
	off_t offs;
	int ptrIsValid;

	if (size < sizeof(*ehdr)) {
		return -ENOEXEC;
	}

	/* Validate header. */
	/* clang-format off */
	ptrIsValid = process_isPtrValid(iehdr, size, ehdr->e_ident, 4);
	if (((ptrIsValid == 0) || (hal_strncmp((char *)ehdr->e_ident, "\177" "ELF", 4) != 0)) || (ehdr->e_shnum == 0U)) {
		return -ENOEXEC;
	}
	/* clang-format on */

	phdr = (void *)ehdr + ehdr->e_phoff;
	if (process_isPtrValid(iehdr, size, phdr, sizeof(*phdr) * ehdr->e_phnum) == 0) {
		return -ENOEXEC;
	}
	for (i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_type != PT_LOAD) {
			if (process_isPtrValid(iehdr, size, ((char *)ehdr) + phdr[i].p_offset, (size_t)phdr[i].p_filesz) == 0) {
				return -ENOEXEC;
			}
			continue;
		}

		offs = (off_t)(Elf64_Off)(phdr[i].p_offset & ~(phdr[i].p_align - 1U));
		misalign = (size_t)phdr[i].p_offset & ((size_t)phdr[i].p_align - 1U);
		filesz = (phdr[i].p_filesz != 0U) ? ((size_t)phdr[i].p_filesz + misalign) : 0UL;
		memsz = (size_t)phdr[i].p_memsz + misalign;
		if ((offs >= (off_t)size) || (memsz < filesz)) {
			return -ENOEXEC;
		}
	}

	shdr = (void *)((char *)ehdr + ehdr->e_shoff);
	if (process_isPtrValid(iehdr, size, shdr, sizeof(*shdr) * ehdr->e_shnum) == 0) {
		return -ENOEXEC;
	}

	shstrshdr = shdr + ehdr->e_shstrndx;
	if (process_isPtrValid(iehdr, size, shstrshdr, sizeof(*shstrshdr)) == 0) {
		return -ENOEXEC;
	}
	snameTab = (char *)ehdr + shstrshdr->sh_offset;
	if (process_isPtrValid(iehdr, size, snameTab, (size_t)shstrshdr->sh_size) == 0) {
		return -ENOEXEC;
	}
	/* Strings must end with NULL character. */
	if ((shstrshdr->sh_size != 0U) && (snameTab[shstrshdr->sh_size - 1U] != '\0')) {
		return -ENOEXEC;
	}

	for (i = 0; i < ehdr->e_shnum; i++) {
		ptrIsValid = process_isPtrValid(iehdr, size, ((char *)ehdr) + shdr[i].sh_offset, (size_t)shdr[i].sh_size);
		if (((shdr[i].sh_type != SHT_NOBITS) && (ptrIsValid == 0)) || (shdr[i].sh_name >= shstrshdr->sh_size)) {
			return -ENOEXEC;
		}
	}

	return 0;
}


/* TODO - adding error handling and unmapping of already mapped segments */
static int process_load32(vm_map_t *map, vm_object_t *o, off_t base, void *iehdr, size_t size, size_t *ustacksz, process_tlsInfo_t *tls)
{
	void *vaddr;
	Elf32_Ehdr *ehdr = iehdr;
	Elf32_Phdr *phdr;
	Elf32_Shdr *shdr, *shstrshdr;
	size_t memsz, filesz, misalign;
	unsigned int i;
	vm_prot_t prot;
	vm_flags_t flags;
	off_t offs;
	char *snameTab;

	if (process_validateElf32(iehdr, size) < 0) {
		return -ENOEXEC;
	}

	shdr = (void *)((char *)ehdr + ehdr->e_shoff);
	shstrshdr = shdr + ehdr->e_shstrndx;
	snameTab = (char *)ehdr + shstrshdr->sh_offset;
	/* Find .tdata and .tbss sections */
	for (i = 0; i < ehdr->e_shnum; i++) {
		if (hal_strcmp(&snameTab[shdr->sh_name], "armtls") == 0) {
			tls->arm_m_tls = (ptr_t)shdr->sh_addr;
		}

		shdr++;
	}

	phdr = (void *)ehdr + ehdr->e_phoff;

	for (i = 0; i < ehdr->e_phnum; i++) {
		if ((phdr->p_type == PT_GNU_STACK) && (phdr->p_memsz != 0U)) {
			*ustacksz = round_page((size_t)phdr->p_memsz);
		}

		if ((phdr->p_type == PT_TLS) && (phdr->p_memsz != 0U)) {
			tls->p_addr = (ptr_t)phdr->p_vaddr;
			tls->p_filesz = (size_t)phdr->p_filesz;
			tls->p_memsz = (size_t)phdr->p_memsz;
			tls->p_align = (size_t)phdr->p_align;
		}

		if ((phdr->p_type != PT_LOAD) || (phdr->p_vaddr == 0U)) {
			phdr++;
			continue;
		}

		vaddr = (void *)(((ptr_t)phdr->p_vaddr & ~(phdr->p_align - 1U)));
		offs = (off_t)(unsigned int)(phdr->p_offset & ~(phdr->p_align - 1U));
		misalign = (size_t)phdr->p_offset & ((size_t)phdr->p_align - 1U);
		filesz = (phdr->p_filesz != 0U) ? ((size_t)phdr->p_filesz + misalign) : 0UL;
		memsz = (size_t)(u32)(phdr->p_memsz + misalign);

		prot = PROT_USER;
		flags = MAP_NONE;

		if ((phdr->p_flags & PF_R) != 0U) {
			prot |= PROT_READ;
		}

		if ((phdr->p_flags & PF_W) != 0U) {
			prot |= PROT_WRITE;
		}

		if ((phdr->p_flags & PF_X) != 0U) {
			prot |= PROT_EXEC;
		}

		if ((filesz != 0U) && ((prot & PROT_WRITE) != 0U)) {
			flags |= MAP_NEEDSCOPY;
		}

		if ((filesz != 0U) && (vm_mmap(map, vaddr, NULL, round_page(filesz), prot, o, base + offs, flags) == NULL)) {
			return -ENOMEM;
		}

		if (filesz != memsz) {
			if ((round_page(memsz) != round_page(filesz)) && (vm_mmap(map, vaddr, NULL, round_page(memsz) - round_page(filesz), prot, NULL, -1, MAP_NONE) == NULL)) {
				return -ENOMEM;
			}

			hal_memset(vaddr + filesz, 0, round_page((ptr_t)vaddr + memsz) - ((ptr_t)vaddr + filesz));
		}
		phdr++;
	}
	return EOK;
}


static int process_load64(vm_map_t *map, vm_object_t *o, off_t base, void *iehdr, size_t size, size_t *ustacksz, process_tlsInfo_t *tls)
{
	void *vaddr;
	size_t i, memsz, filesz, misalign;
	Elf64_Ehdr *ehdr = iehdr;
	Elf64_Phdr *phdr;
	Elf64_Shdr *shdr, *shstrshdr;
	vm_prot_t prot;
	vm_flags_t flags;
	off_t offs;
	char *snameTab;

	if (process_validateElf64(iehdr, size) < 0) {
		return -ENOEXEC;
	}

	shdr = (void *)((char *)ehdr + ehdr->e_shoff);
	shstrshdr = shdr + ehdr->e_shstrndx;
	snameTab = (char *)ehdr + shstrshdr->sh_offset;
	/* Find .tdata and .tbss sections */
	for (i = 0; i < ehdr->e_shnum; i++) {
		if (hal_strcmp(&snameTab[shdr->sh_name], "armtls") == 0) {
			tls->arm_m_tls = (ptr_t)shdr->sh_addr;
		}

		shdr++;
	}

	phdr = (void *)ehdr + ehdr->e_phoff;

	for (i = 0; i < ehdr->e_phnum; i++) {
		if ((phdr->p_type == PT_GNU_STACK) && (phdr->p_memsz != 0U)) {
			*ustacksz = round_page((size_t)phdr->p_memsz);
		}

		if ((phdr->p_type == PT_TLS) && (phdr->p_memsz != 0U)) {
			tls->p_addr = (ptr_t)phdr->p_vaddr;
			tls->p_filesz = (size_t)phdr->p_filesz;
			tls->p_memsz = (size_t)phdr->p_memsz;
			tls->p_align = (size_t)phdr->p_align;
		}

		if ((phdr->p_type != PT_LOAD) || (phdr->p_vaddr == 0U)) {
			phdr++;
			continue;
		}

		vaddr = (void *)((ptr_t)(phdr->p_vaddr & ~((ptr_t)phdr->p_align - 1U)));
		offs = (off_t)(unsigned int)(phdr->p_offset & ~(phdr->p_align - 1U));
		misalign = (size_t)phdr->p_offset & ((size_t)phdr->p_align - 1U);
		filesz = (phdr->p_filesz != 0U) ? ((size_t)phdr->p_filesz + misalign) : 0U;
		memsz = (size_t)phdr->p_memsz + misalign;

		prot = PROT_USER;
		flags = MAP_NONE;

		if ((phdr->p_flags & PF_R) != 0U) {
			prot |= PROT_READ;
		}

		if ((phdr->p_flags & PF_W) != 0U) {
			prot |= PROT_WRITE;
		}

		if ((phdr->p_flags & PF_X) != 0U) {
			prot |= PROT_EXEC;
		}

		if ((filesz != 0U) && ((prot & PROT_WRITE) != 0U)) {
			flags |= MAP_NEEDSCOPY;
		}

		if ((filesz != 0U) && (vm_mmap(map, vaddr, NULL, round_page(filesz), prot, o, base + offs, flags) == NULL)) {
			return -ENOMEM;
		}

		if (filesz != memsz) {
			if ((round_page(memsz) != round_page(filesz)) && (vm_mmap(map, vaddr, NULL, round_page(memsz) - round_page(filesz), prot, NULL, -1, MAP_NONE) == NULL)) {
				return -ENOMEM;
			}

			hal_memset(vaddr + filesz, 0, round_page((ptr_t)vaddr + memsz) - ((ptr_t)vaddr + filesz));
		}
		phdr++;
	}
	return EOK;
}


static int process_load(process_t *process, vm_object_t *o, off_t base, size_t size, void **ustack, void **entry)
{
	void *stack;
	Elf64_Ehdr *ehdr;
	vm_map_t *map = process->mapp;
	size_t ustacksz = SIZE_USTACK;
	int err = EOK;
	process_tlsInfo_t tlsNew;

	hal_memset(&tlsNew, 0, sizeof(tlsNew));
	size = round_page(size);

	ehdr = vm_mmap(process_common.kmap, NULL, NULL, size, PROT_READ, o, base, MAP_NONE);
	if (ehdr == NULL) {
		return -ENOMEM;
	}

	switch (ehdr->e_ident[4]) {
		/* 32-bit binary */
		case 1:
			*entry = (void *)(ptr_t)((Elf32_Ehdr *)ehdr)->e_entry;
			err = process_load32(map, o, base, ehdr, size, &ustacksz, &tlsNew);
			break;

		/* 64-bit binary */
		case 2:
			*entry = (void *)(ptr_t)ehdr->e_entry;
			err = process_load64(map, o, base, ehdr, size, &ustacksz, &tlsNew);
			break;

		default:
			err = -ENOEXEC;
			break;
	}
	(void)vm_munmap(process_common.kmap, ehdr, size);

	if (err < 0) {
		return err;
	}

	err = process_tlsAssign(process, &tlsNew);
	if (err < 0) {
		return err;
	}

	/* Allocate and map user stack */
	stack = vm_mmap(map, map->pmap.end - ustacksz, NULL, ustacksz, PROT_READ | PROT_WRITE | PROT_USER, NULL, -1, MAP_NONE);
	if (stack == NULL) {
		return -ENOMEM;
	}

	*ustack = stack + ustacksz;

	threads_canaryInit(proc_current(), stack);

	return EOK;
}

#else

struct _reloc {
	void *vbase;
	void *pbase;
	size_t size;
	unsigned int misalign;
};


static int process_relocate(struct _reloc *reloc, size_t relocsz, char **addr)
{
	size_t i;

	if ((ptr_t)(*addr) == 0U) {
		return 0;
	}

	for (i = 0; i < relocsz; ++i) {
		if ((ptr_t)reloc[i].vbase <= (ptr_t)(*addr) && (ptr_t)reloc[i].vbase + reloc[i].size > (ptr_t)(*addr)) {
			(*addr) = (void *)((ptr_t)(*addr) - (ptr_t)reloc[i].vbase + (ptr_t)reloc[i].pbase);
			return 0;
		}
	}

	return -1;
}


static int process_load(process_t *process, vm_object_t *o, off_t base, size_t size, void **ustack, void **entry)
{
	void *stack, *paddr;
	Elf32_Ehdr *ehdr;
	Elf32_Phdr *phdr, *phdrCurr;
	Elf32_Shdr *shdr, *shstrshdr, *shdrCurr;
	Elf32_Rela rela;
	unsigned int relocsz = 0, reloffs;
	vm_prot_t prot;
	vm_flags_t flags;
	int badreloc = 0, err;
	unsigned int i, j;
	void *relptr;
	char *snameTab;
	ptr_t *got;
	struct _reloc reloc[PROCESS_RELOC_MAX];
	size_t stacksz = SIZE_USTACK;
	process_tlsInfo_t tlsNew;

	if (o != VM_OBJ_PHYSMEM) {
		return -ENOEXEC;
	}

	ehdr = (void *)(ptr_t)base;

	err = process_validateElf32(ehdr, size);
	if (err < 0) {
		return err;
	}

	hal_memset(process->reloc, 0, sizeof(process->reloc));
	hal_memset(&tlsNew, 0, sizeof(tlsNew));
	phdr = (void *)ehdr + ehdr->e_phoff;

	for (i = 0U; i < ehdr->e_phnum; i++) {
		phdrCurr = &phdr[i];

		if (phdrCurr->p_type == PT_GNU_STACK && phdrCurr->p_memsz != 0U) {
			stacksz = round_page(phdrCurr->p_memsz);
		}

		if ((phdrCurr->p_type == PT_TLS) && (phdrCurr->p_memsz != 0U)) {
			tlsNew.p_addr = (ptr_t)phdrCurr->p_vaddr;
			tlsNew.p_filesz = (size_t)phdrCurr->p_filesz;
			tlsNew.p_memsz = (size_t)phdrCurr->p_memsz;
			tlsNew.p_align = (size_t)phdrCurr->p_align;
		}

		if (phdrCurr->p_type != PT_LOAD) {
			continue;
		}

		reloffs = 0;
		prot = PROT_USER;
		flags = MAP_NONE;
		paddr = (char *)ehdr + phdrCurr->p_offset;

		if ((phdrCurr->p_flags & PF_R) != 0U) {
			prot |= PROT_READ;
		}

		if ((phdrCurr->p_flags & PF_X) != 0U) {
			prot |= PROT_EXEC;

			if ((process->imapp != NULL) &&
					(((ptr_t)base < (ptr_t)process->imapp->start) ||
							((ptr_t)base > (ptr_t)process->imapp->stop))) {
				paddr = vm_mmap(process->imapp, NULL, NULL, round_page(phdrCurr->p_memsz), prot, NULL, -1, flags);
				if (paddr == NULL) {
					return -ENOMEM;
				}

				hal_memcpy((char *)paddr, (char *)ehdr + phdrCurr->p_offset, phdrCurr->p_filesz);
				hal_cacheOnInstrLoad((ptr_t)paddr, phdrCurr->p_memsz);
			}
		}

		if ((phdrCurr->p_flags & PF_W) != 0U) {
			prot |= PROT_WRITE;

			reloffs = phdrCurr->p_vaddr % SIZE_PAGE;

			paddr = vm_mmap(process->mapp, NULL, NULL, round_page(phdrCurr->p_memsz + reloffs), prot, NULL, -1, flags);
			if (paddr == NULL) {
				return -ENOMEM;
			}

			if (phdrCurr->p_filesz != 0U) {
				if ((phdrCurr->p_offset + phdrCurr->p_filesz) > size) {
					return -ENOEXEC;
				}

				hal_memcpy((char *)paddr + reloffs, (char *)ehdr + phdrCurr->p_offset, phdrCurr->p_filesz);
			}

			hal_memset((char *)paddr, 0, reloffs);
			hal_memset((char *)paddr + reloffs + phdrCurr->p_filesz, 0, round_page(phdrCurr->p_memsz + reloffs) - phdrCurr->p_filesz - reloffs);
		}

		if (relocsz >= PROCESS_RELOC_MAX) {
			return -ENOMEM;
		}

		reloc[relocsz].vbase = (void *)phdrCurr->p_vaddr;
		reloc[relocsz].pbase = (void *)((char *)paddr + reloffs);
		reloc[relocsz].size = phdrCurr->p_memsz;
		reloc[relocsz].misalign = phdrCurr->p_offset & (phdrCurr->p_align - 1U);
		++relocsz;
	}

	for (i = 0U; i < relocsz; i++) {
		process->reloc[i] = reloc[i].pbase;
	}

	shdr = (void *)((char *)ehdr + ehdr->e_shoff);
	shstrshdr = shdr + ehdr->e_shstrndx;

	snameTab = (char *)ehdr + shstrshdr->sh_offset;

	/* Find .got section */
	for (i = 0U; i < ehdr->e_shnum; i++) {
		if (hal_strcmp(&snameTab[shdr->sh_name], ".got") == 0) {
			break;
		}

		shdr++;
	}

	if (i >= ehdr->e_shnum) {
		return -ENOEXEC;
	}

	got = (ptr_t *)shdr->sh_addr;
	if (process_relocate(reloc, relocsz, (char **)&got) < 0) {
		return -ENOEXEC;
	}

	/* Perform .got relocations */
	/* This is non classic approach to .got relocation. We use .got itselft
	 * instead of .rel section. */
	for (i = 0U; i < shdr->sh_size / 4U; ++i) {
		if (process_relocate(reloc, relocsz, (char **)&got[i]) < 0) {
			return -ENOEXEC;
		}
	}

	*entry = (void *)(unsigned long)ehdr->e_entry;
	if (process_relocate(reloc, relocsz, (char **)entry) < 0) {
		return -ENOEXEC;
	}

	shdr = (void *)((char *)ehdr + ehdr->e_shoff);
	/* Perform data, init_array and fini_array relocation */
	for (i = 0U; i < ehdr->e_shnum; i++) {
		shdrCurr = &shdr[i];
		if ((shdrCurr->sh_size == 0U) || (shdrCurr->sh_entsize == 0U)) {
			continue;
		}

		/* strncmp as there may be multiple .rela.* or .rel.* sections for different sections. */
		if ((hal_strncmp(&snameTab[shdrCurr->sh_name], ".rela.", 6) != 0) && (hal_strncmp(&snameTab[shdrCurr->sh_name], ".rel.", 5) != 0)) {
			continue;
		}

		for (j = 0U; j < (shdrCurr->sh_size / shdrCurr->sh_entsize); ++j) {
			/* Valid for both Elf32_Rela and Elf32_Rel, due to correct size being stored in sh->sh_entsize. */
			/* For .rel. section make sure not to access addend field! */
			hal_memcpy(&rela, (Elf32_Rela *)((ptr_t)shdrCurr->sh_offset + (ptr_t)ehdr + (j * shdrCurr->sh_entsize)), shdrCurr->sh_entsize);

			if (hal_isRelReloc(ELF32_R_TYPE(rela.r_info)) == 0) {
				continue;
			}

			relptr = (void *)rela.r_offset;
			if (process_relocate(reloc, relocsz, (char **)&relptr) < 0) {
				return -ENOEXEC;
			}

			/* Don't modify ELF file! */
			if (((ptr_t)relptr >= (ptr_t)base) && ((ptr_t)relptr < ((ptr_t)base + size))) {
				++badreloc;
				continue;
			}

			/* NOTE: Build process on NOMMU compiles a position-dependend binary but kernel treats it as a PIE. */
			/* There is no need to look at the symbol and perform calculations as it is already done by static linker. */

			if (process_relocate(reloc, relocsz, relptr) < 0) {
				return -ENOEXEC;
			}
		}
	}

	shdr = (void *)((char *)ehdr + ehdr->e_shoff);
	/* Perform relocation for armtls (if it exists) */
	for (i = 0U; i < ehdr->e_shnum; i++) {
		shdrCurr = &shdr[i];
		if (hal_strcmp(&snameTab[shdrCurr->sh_name], "armtls") == 0) {
			tlsNew.arm_m_tls = (ptr_t)shdrCurr->sh_addr;
			if (process_relocate(reloc, relocsz, (char **)&tlsNew.arm_m_tls) < 0) {
				return -ENOEXEC;
			}
		}
	}

	/* Perform relocation for TLS memory (if it exists) */
	if (tlsNew.p_memsz != 0U) {
		relptr = (void *)tlsNew.p_addr;
		if (process_relocate(reloc, relocsz, (char **)&relptr) < 0) {
			return -ENOEXEC;
		}

		tlsNew.p_addr = (ptr_t)relptr;
	}

	err = process_tlsAssign(process, &tlsNew);
	if (err < 0) {
		return err;
	}

	/* Allocate and map user stack */
	stack = vm_mmap(process->mapp, NULL, NULL, stacksz, PROT_READ | PROT_WRITE | PROT_USER, NULL, -1, MAP_NONE);
	if (stack == NULL) {
		return -ENOMEM;
	}

	process->got = (void *)got;
	*ustack = stack + stacksz;

	threads_canaryInit(proc_current(), stack);

	if (badreloc != 0) {
		if ((process->path != NULL) && (process->path[0] != '\0')) {
			lib_printf("app %s: ", process->path);
		}
		else {
			lib_printf("process %d: ", process_getPid(process));
		}

		lib_printf("Found %d badreloc%c\n", badreloc, (badreloc > 1) ? 's' : ' ');
	}

	return EOK;
}

#endif

static void *proc_copyargs(char **args)
{
	size_t argc, argLen, ptrsLen, len = 0U;
	void *storage;
	char **kargs, *p;

	if (args == NULL) {
		return NULL;
	}

	for (argc = 0U; args[argc] != NULL; ++argc) {
		argLen = hal_strlen(args[argc]) + 1U;
		if (__builtin_add_overflow(len, argLen, &len)) {
			return NULL;
		}
	}

	if (__builtin_mul_overflow((argc + 1U), sizeof(char *), &ptrsLen)) {
		return NULL;
	}

	if (__builtin_add_overflow(len, ptrsLen, &len)) {
		return NULL;
	}

	storage = vm_kmalloc(len);
	if (storage == NULL) {
		return NULL;
	}
	kargs = storage;

	kargs[argc] = NULL;

	p = (char *)storage + ptrsLen;

	while (argc-- > 0U) {
		argLen = hal_strlen(args[argc]) + 1U;
		hal_memcpy(p, args[argc], argLen);
		kargs[argc] = p;
		p += argLen;
	}

	return storage;
}


static void *process_putargs(void *stack, char ***argsp, int *count)
{
	size_t argc, len;
	char **args_stack, **args = *argsp;

	for (argc = 0U; (args != NULL) && (args[argc] != NULL); ++argc) {
	}

	stack -= (argc + 1U) * sizeof(char *);
	args_stack = stack;
	args_stack[argc] = NULL;

	for (argc = 0; (args != NULL) && (args[argc] != NULL); ++argc) {
		len = hal_strlen(args[argc]) + 1U;
		stack -= SIZE_STACK_ARG(len);
		hal_memcpy(stack, args[argc], len);
		args_stack[argc] = stack;
	}

	*argsp = args_stack;
	*count = (int)argc;

	return stack;
}


static void process_exec(thread_t *current, process_spawn_t *spawn)
{
	void *stack, *entry = NULL;
	int err = EOK, count;
	void *cleanupFn = NULL;
	unsigned int i = 0;
	spinlock_ctx_t sc;
	const struct stackArg args[] = {
		{ &spawn->envp, sizeof(spawn->envp) },
		{ &spawn->argv, sizeof(spawn->argv) },
		{ &count, sizeof(count) },
		{ &cleanupFn, sizeof(cleanupFn) }
	};

	current->process->argv = spawn->argv;
	current->process->envp = spawn->envp;

#ifndef NOMMU
	err = vm_mapCreate(&current->process->map, (void *)(VADDR_MIN + SIZE_PAGE), (void *)VADDR_USR_MAX);
	if (err == EOK) {
		proc_changeMap(current->process, &current->process->map, NULL, &current->process->map.pmap);
	}
	(void)i;
#else
	(void)pmap_create(&current->process->map.pmap, NULL, NULL, NULL);
	proc_changeMap(current->process, (spawn->map != NULL) ? spawn->map : process_common.kmap, spawn->imap, &current->process->map.pmap);
	current->process->entries = NULL;

	if (spawn->prog != NULL) {
		/* Add instruction maps */
		for (i = 0; i < spawn->prog->imapSz; ++i) {
			if (err != EOK) {
				break;
			}
			err = pmap_addMap(current->process->pmapp, spawn->prog->imaps[i]);
		}

		/* Add data/io maps */
		for (i = 0; i < spawn->prog->dmapSz; ++i) {
			if (err != EOK) {
				break;
			}
			err = pmap_addMap(current->process->pmapp, spawn->prog->dmaps[i]);
		}
	}
#endif

	if (err == EOK) {
		pmap_switch(current->process->pmapp);
		err = process_load(current->process, spawn->object, spawn->offset, spawn->size, &stack, &entry);
	}

	if (err == EOK) {
		stack = process_putargs(stack, &spawn->envp, &count);
		stack = process_putargs(stack, &spawn->argv, &count);
		hal_stackPutArgs(&stack, sizeof(args) / sizeof(args[0]), args);
	}

	if (spawn->parent == NULL) {
		/* if execing without vfork */
		hal_spinlockDestroy(&spawn->sl);
		(void)vm_objectPut(spawn->object);
	}
	else {
		hal_spinlockSet(&spawn->sl, &sc);
		spawn->state = FORKED;
		(void)proc_threadWakeup(&spawn->wq);
		hal_spinlockClear(&spawn->sl, &sc);
	}

	if (err == EOK) {
		err = process_tlsInit(current->process, &current->tls);
	}

	if (err != EOK) {
		current->ustack = NULL;
		(void)threads_sigpost(current->process, current, SIGKILL);
		proc_threadEnd();
	}

	trace_eventProcessExec(current);

	hal_cpuDisableInterrupts();
	_hal_cpuSetKernelStack(current->kstack + current->kstacksz);
	hal_cpuSetGot(current->process->got);

	if (current->tls.base != NULL) {
		hal_cpuTlsSet(&current->tls, current->context);
	}

	hal_cpuSmpSync();
	proc_cpuTimeKernelLeave(current);
	hal_jmp(entry, current->kstack + current->kstacksz, stack, 0, NULL);
}


__attribute__((noreturn)) static void proc_spawnThreadEnd(process_spawn_t *spawn, int state)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&spawn->sl, &sc);
	spawn->state = state;
	(void)proc_threadWakeup(&spawn->wq);
	hal_spinlockClear(&spawn->sl, &sc);

	proc_threadEnd();
}


static void proc_spawnThread(void *arg)
{
	thread_t *current = proc_current();
	process_spawn_t *spawn = arg;
	int ret;

	/* temporary: create new posix process */
	if (spawn->parent != NULL) {
		ret = posix_clone(process_getPid(spawn->parent->process));
		if (ret < 0) {
			proc_spawnThreadEnd(spawn, ret);
		}
		current->process->posix = 1U;

		/*
		 * Spawn loads a new process image, so it has to close cloexec descriptors
		 * and mark the process as having exec'd, exactly as the execve path does.
		 */
		(void)posix_exec();
	}

	process_exec(current, spawn);
}


static int proc_spawn(vm_object_t *object, const syspage_prog_t *prog, vm_map_t *imap, vm_map_t *map, off_t offset, size_t size, const char *path, char **argv, char **envp)
{
	int pid;
	process_spawn_t spawn;
	spinlock_ctx_t sc;

	if (argv != NULL) {
		argv = proc_copyargs(argv);
		if (argv == NULL) {
			return -ENOMEM;
		}
	}

	if (envp != NULL) {
		envp = proc_copyargs(envp);
		if (envp == NULL) {
			vm_kfree(argv);
			return -ENOMEM;
		}
	}

	spawn.object = object;
	spawn.offset = offset;
	spawn.size = size;
	spawn.wq = NULL;
	spawn.state = FORKING;
	spawn.argv = argv;
	spawn.envp = envp;
	spawn.parent = proc_current();
	spawn.map = map;
	spawn.imap = imap;
	spawn.prog = prog;

	hal_spinlockCreate(&spawn.sl, "spawnsl");

	pid = proc_start(proc_spawnThread, &spawn, path);
	if (pid > 0) {
		hal_spinlockSet(&spawn.sl, &sc);
		while (spawn.state == FORKING) {
			(void)proc_threadWait(&spawn.wq, &spawn.sl, 0, &sc);
		}
		hal_spinlockClear(&spawn.sl, &sc);
	}
	else {
		vm_kfree(argv);
		vm_kfree(envp);
	}

	hal_spinlockDestroy(&spawn.sl);
	(void)vm_objectPut(spawn.object);
	return spawn.state < 0 ? spawn.state : pid;
}


int proc_fileSpawn(const char *path, char **argv, char **envp)
{
	int err;
	oid_t oid;
	vm_object_t *object;

	err = proc_lookup(path, NULL, &oid);
	if (err < 0) {
		return err;
	}

	err = vm_objectGet(&object, oid);
	if (err < 0) {
		return err;
	}

	return proc_spawn(object, NULL, NULL, NULL, 0, object->size, path, argv, envp);
}


int proc_syspageSpawnName(const char *imap, const char *dmap, const char *name, char **argv)
{
	const syspage_map_t *sysMap, *codeMap;
	const syspage_prog_t *prog = syspage_progNameResolve(name);
	const unsigned int readExecAttr = (unsigned int)mAttrRead | (unsigned int)mAttrExec;
	const unsigned int readWriteAttr = (unsigned int)mAttrRead | (unsigned int)mAttrWrite;
	vm_map_t *imapp = NULL, *dmapp;

	if (prog == NULL) {
		return -ENOENT;
	}

	if (imap == NULL) {
		codeMap = syspage_mapIdResolve(prog->imaps[0]);
	}
	else {
		codeMap = syspage_mapNameResolve(imap);
		if (codeMap == NULL) {
			return -EINVAL;
		}
	}

	if (codeMap != NULL) {
		if ((codeMap->attr & readExecAttr) != readExecAttr) {
			return -EINVAL;
		}

		/* NOTE: imapp can be NULL */
		imapp = vm_getSharedMap((int)codeMap->id);
	}

	sysMap = (dmap == NULL) ? syspage_mapIdResolve(prog->dmaps[0]) : syspage_mapNameResolve(dmap);
	if (sysMap == NULL || (sysMap->attr & readWriteAttr) != readWriteAttr) {
		return -EINVAL;
	}
	dmapp = vm_getSharedMap((int)sysMap->id);

	return proc_syspageSpawn(prog, imapp, dmapp, name, argv);
}


int proc_syspageSpawn(const syspage_prog_t *program, vm_map_t *imap, vm_map_t *map, const char *path, char **argv)
{
	return proc_spawn(VM_OBJ_PHYSMEM, program, imap, map, (off_t)program->start, program->end - program->start, path, argv, NULL);
}


/* (v)fork/exec/exit */


static size_t process_parentKstacksz(thread_t *parent)
{
	return parent->kstacksz - (((size_t)hal_cpuGetSP(parent->context)) - ((size_t)parent->kstack));
}


static void process_restoreParentKstack(thread_t *current, thread_t *parent)
{
	hal_memcpy(hal_cpuGetSP(parent->context), current->parentkstack, process_parentKstacksz(parent));
	vm_kfree(current->parentkstack);
}


void proc_vforkedDied(thread_t *thread, int state)
{
	spinlock_ctx_t sc;
	process_spawn_t *spawn = thread->execdata;

	thread->execdata = NULL;
	thread->ustack = NULL;
	_coredump_processDetach(thread->process);
	proc_changeMap(thread->process, NULL, NULL, NULL);

	proc_kill(thread->process);

	/* Only possible in the case of `initthread` exit or failure to fork. */
	if (spawn->parent == NULL) {
		hal_spinlockDestroy(&spawn->sl);
		(void)vm_objectPut(spawn->object);
	}
	else {
		process_restoreParentKstack(thread, spawn->parent);

		hal_spinlockSet(&spawn->sl, &sc);
		spawn->state = state;
		(void)proc_threadWakeup(&spawn->wq);
		hal_spinlockClear(&spawn->sl, &sc);
	}
}


thread_t *proc_vforkParent(const thread_t *thread)
{
	const process_spawn_t *spawn = thread->execdata;

	return (spawn != NULL) ? spawn->parent : NULL;
}


__attribute__((noreturn)) static void proc_vforkedExit(thread_t *current, int state)
{
	proc_vforkedDied(current, state);
	proc_threadEnd();
}


void proc_exit(int code)
{
	thread_t *current = proc_current();
	process_spawn_t *spawn = current->execdata;
	arg_t args[2];

	proc_setExit(current->process, code);

	if (spawn != NULL) {
		hal_cpuDisableInterrupts();
		if (spawn->parent != NULL) {
			current->kstack = current->execkstack;
			_hal_cpuSetKernelStack(current->kstack + current->kstacksz);
		}

		args[0] = (arg_t)current;
		args[1] = (arg_t)FORKED;
		/* parasoft-suppress-next-line MISRAC2012-RULE_11_1 "Function can accept two different types of first argument" */
		hal_jmp(proc_vforkedExit, current->kstack + current->kstacksz, NULL, 2, args);
	}

	proc_kill(current->process);
}


static void process_vforkThread(void *arg)
{
	process_spawn_t *spawn = arg;
	thread_t *current, *parent;
	spinlock_ctx_t sc;
	int ret, prio;

	current = proc_current();
	parent = spawn->parent;
	ret = posix_clone(process_getPid(spawn->parent->process));
	if (ret < 0) {
		proc_spawnThreadEnd(spawn, ret);
	}
	current->process->posix = 1U;

	/* POSIX: A child created via fork inherits a copy of its parent's signal mask */
	threads_setSigmask(current, parent->sigmask);

	/* POSIX: A child created via fork inherits the scheduling priority of its parent */
	if (proc_threadPriority(parent, PH_GET_PRIO, &prio) == EOK) {
		(void)proc_threadPriority(current, prio, NULL);
	}

	/* No reaper race, parent is kept until current thread releases */
	ret = proc_cloneSigactions(parent->process, current->process);
	if (ret < 0) {
		proc_spawnThreadEnd(spawn, ret);
	}

	hal_spinlockSet(&spawn->sl, &sc);
	while (spawn->state < FORKING) {
		(void)proc_threadWait(&spawn->wq, &spawn->sl, 0, &sc);
	}
	hal_spinlockClear(&spawn->sl, &sc);

	/* Copy parent kernel stack */
	current->parentkstack = vm_kmalloc(process_parentKstacksz(parent));
	if (current->parentkstack == NULL) {
		proc_spawnThreadEnd(spawn, -ENOMEM);
	}

	hal_memcpy(current->parentkstack, hal_cpuGetSP(parent->context), process_parentKstacksz(parent));

	current->execkstack = current->kstack;
	current->execdata = spawn;

	hal_memcpy(&current->process->tlsTemplate, &parent->process->tlsTemplate, sizeof(current->process->tlsTemplate));
	hal_memcpy(&current->tls, &parent->tls, sizeof(hal_tls_t));
#ifdef NOMMU
	hal_memcpy(current->process->reloc, parent->process->reloc, sizeof(current->process->reloc));
#endif

	ret = proc_resourcesCopy(parent->process);
	if (ret < 0) {
		vm_kfree(current->parentkstack);
		current->execdata = NULL; /* will be freed inside parent's proc_vfork() cleanup */
		current->execkstack = NULL;

		proc_spawnThreadEnd(spawn, ret);
	}

	proc_changeMap(current->process, parent->process->mapp, parent->process->imapp, parent->process->pmapp);
	pmap_switch(current->process->pmapp);

	current->ustack = parent->ustack;

	hal_cpuDisableInterrupts();
	current->kstack = parent->kstack;
	_hal_cpuSetKernelStack(current->kstack + current->kstacksz);

	if (current->tls.base != NULL) {
		hal_cpuTlsSet(&current->tls, current->context);
	}

	/* Start execution from parent suspend point */
	proc_longjmp(parent->context);
}


int proc_vfork(void)
{
	thread_t *current;
	int pid, isparent = 1, ret;
	process_spawn_t *spawn;
	spinlock_ctx_t sc;
	int state_tmp;

	current = proc_current();
	if (current == NULL) {
		return -EINVAL;
	}

	spawn = vm_kmalloc(sizeof(*spawn));
	if (spawn == NULL) {
		return -ENOMEM;
	}

	hal_spinlockCreate(&spawn->sl, "execsl");

	spawn->object = NULL;
	spawn->offset = 0;
	spawn->size = 0;
	spawn->wq = NULL;
	spawn->state = PREFORK;
	spawn->parent = current;
	spawn->prog = NULL;

	pid = proc_start(process_vforkThread, spawn, NULL);
	if (pid < 0) {
		hal_spinlockDestroy(&spawn->sl);
		vm_kfree(spawn);
		return pid;
	}

	/* Signal forking state to vfork thread */
	hal_spinlockSet(&spawn->sl, &sc);
	if (spawn->state == PREFORK) {
		spawn->state = FORKING;
	}
	(void)proc_threadWakeup(&spawn->wq);

	do {
		/*
		 * proc_threadWait call stores context on the stack - this allows to execute child
		 * thread starting from this point
		 */
		(void)proc_threadWait(&spawn->wq, &spawn->sl, 0, &sc);
		isparent = (proc_current() == current) ? 1 : 0;
		state_tmp = spawn->state;
	} while ((state_tmp < FORKED) && (state_tmp > 0) && (isparent != 0));

	hal_spinlockClear(&spawn->sl, &sc);

	if (isparent != 0) {
		hal_spinlockDestroy(&spawn->sl);
		(void)vm_objectPut(spawn->object);
		ret = spawn->state;
		vm_kfree(spawn);
		if ((ret < 0) && (posix_getppid(pid) == process_getPid(current->process))) {
			/*
			 * if the child managed to register itself within posix subsystem before
			 * failure, wait for its complete death and cleanup its posix metadata.
			 */
			(void)posix_waitpid(pid, NULL, 0);
		}
		return (ret < 0) ? ret : pid;
	}

	return 0;
}


#ifndef NOMMU
static int process_copy(void)
{
	thread_t *parent, *current = proc_current();
	process_spawn_t *spawn = current->execdata;
	process_t *process = current->process;
	parent = spawn->parent;

	/* these resources should get cleaned up by process_destroy */
	if (parent->process->path != NULL) {
		process->path = lib_strdup(parent->process->path);
		if (process->path == NULL) {
			return -ENOMEM;
		}
	}

	if (parent->process->argv != NULL) {
		process->argv = proc_copyargs(parent->process->argv);
		if (process->argv == NULL) {
			return -ENOMEM;
		}
	}

	if (parent->process->envp != NULL) {
		process->envp = proc_copyargs(parent->process->envp);
		if (process->envp == NULL) {
			return -ENOMEM;
		}
	}

	/* Avoid ustack access while map is invalid */
	current->ustack = NULL;

	if (vm_mapCreate(&process->map, parent->process->mapp->start, parent->process->mapp->stop) < 0) {
		return -ENOMEM;
	}

	if (vm_mapCopy(process, &process->map, parent->process->mapp) < 0) {
		return -ENOMEM;
	}

	proc_changeMap(process, &process->map, process->imapp, &process->map.pmap);

	current->ustack = parent->ustack;

	hal_cpuSmpSync();

	pmap_switch(process->pmapp);
	return EOK;
}
#endif


int proc_release(void)
{
	thread_t *current, *parent;
	process_spawn_t *spawn;
	spinlock_ctx_t sc;

	current = proc_current();

	spawn = current->execdata;
	if (spawn == NULL) {
		return -EINVAL;
	}

	parent = spawn->parent;
	if (parent == NULL) {
		return -EINVAL;
	}

	process_restoreParentKstack(current, parent);

	current->execdata = NULL;
	current->parentkstack = NULL;

	hal_spinlockSet(&spawn->sl, &sc);
	spawn->state = FORKED;
	(void)proc_threadWakeup(&spawn->wq);
	hal_spinlockClear(&spawn->sl, &sc);

	return EOK;
}


int proc_fork(void)
{
	int err = -ENOSYS;
#ifndef NOMMU
	thread_t *current, *parent;
	unsigned int sigmask;
	arg_t args[2];

	err = proc_vfork();
	if (err == 0) {
		current = proc_current();

		/* Mask all signals - during process_copy(), incoming signal might try
		 * to access our not-yet existent stack */
		sigmask = current->sigmask;
		threads_setSigmask(current, 0xffffffffU);
		err = process_copy();
		threads_setSigmask(current, sigmask);

		hal_cpuDisableInterrupts();
		current->kstack = current->execkstack;
		_hal_cpuSetKernelStack(current->kstack + current->kstacksz);

		/* Copy parent context to child kstack in case of signal handling on fork return */
		parent = ((process_spawn_t *)current->execdata)->parent;
		hal_memcpy(current->kstack + current->kstacksz - sizeof(cpu_context_t),
				parent->kstack + parent->kstacksz - sizeof(cpu_context_t), sizeof(cpu_context_t));

		hal_cpuSmpSync();

		if (err < 0) {
			args[0] = (arg_t)current;
			args[1] = (arg_t)err;
			/* parasoft-suppress-next-line MISRAC2012-RULE_11_1 "Function can accept two different types of first argument" */
			hal_jmp(proc_vforkedExit, (unsigned char *)current->kstack + current->kstacksz, NULL, 2, args);
		}
		else {
			hal_cpuEnableInterrupts();
		}
	}
#endif
	return err;
}


static int process_execve(thread_t *current)
{
	process_spawn_t *spawn = current->execdata;
	thread_t *parent = spawn->parent;
	vm_map_t *map, *imap;

	/* The old user stack is no longer valid */
	current->ustack = NULL;

	_coredump_processDetach(current->process);

	/* Restore kernel stack of parent thread */
	if (parent != NULL) {
		process_restoreParentKstack(current, parent);
	}
	else {
		/* Reinitialize process */
		map = current->process->mapp;
		imap = current->process->imapp;
		proc_changeMap(current->process, NULL, NULL, NULL);
		pmap_switch(&process_common.kmap->pmap);

		vm_mapDestroy(current->process, map);

		if (imap != NULL) {
			vm_mapDestroy(current->process, imap);
		}

		proc_resourcesDestroy(current->process);
		proc_portsDestroy(current->process);
	}

	current->execkstack = NULL;
	current->parentkstack = NULL;
	current->execdata = NULL;

	/* POSIX: The initial thread of the new process shall inherit signal mask and pending signals from the calling thread. */
	proc_resetExecSigactions();

	/* Close cloexec file descriptors */
	(void)posix_exec();

	trace_eventSyscallExit((unsigned int)syscall_exec, proc_getTid(current));
	process_exec(current, spawn);

	/* Not reached */
	return 0;
}


int proc_execve(const char *path, char **argv, char **envp)
{
	thread_t *current;
	char *kpath;
	process_spawn_t sspawn, *spawn;
	arg_t args[1];

	oid_t oid;
	vm_object_t *object;
	int err;

	current = proc_current();

	kpath = lib_strdup(path);
	if (kpath == NULL) {
		return -ENOMEM;
	}

	if (argv != NULL) {
		argv = proc_copyargs(argv);
		if (argv == NULL) {
			vm_kfree(kpath);
			return -ENOMEM;
		}
	}

	if (envp != NULL) {
		envp = proc_copyargs(envp);
		if (envp == NULL) {
			vm_kfree(kpath);
			vm_kfree(argv);
			return -ENOMEM;
		}
	}

	err = proc_lookup(path, NULL, &oid);
	if (err < 0) {
		vm_kfree(kpath);
		vm_kfree(argv);
		vm_kfree(envp);
		return err;
	}

	err = vm_objectGet(&object, oid);
	if (err < 0) {
		vm_kfree(kpath);
		vm_kfree(argv);
		vm_kfree(envp);
		return err;
	}

	/* Terminate other threads */
	proc_threadsDestroy(&current->process->threads, current);

	/* Wait for other threads termination before changing memory maps */
	while ((proc_threadsOther(current) != 0) && (current->exit == 0U)) {
		(void)proc_join(-1, 0);
	}

	if (current->exit != 0U) {
		/* Killed (e.g. by another thread crash) */
		(void)vm_objectPut(object);
		vm_kfree(kpath);
		vm_kfree(argv);
		vm_kfree(envp);
		return -EINTR;
	}

	spawn = current->execdata;
	if (spawn == NULL) {
		spawn = current->execdata = &sspawn;
		hal_spinlockCreate(&spawn->sl, "spawn");
		spawn->wq = NULL;
		spawn->state = FORKED;
		spawn->parent = NULL;
	}

	spawn->argv = argv;
	spawn->envp = envp;

	spawn->object = object;
	spawn->offset = 0;
	spawn->size = object->size;
	spawn->prog = NULL;

	vm_kfree(current->process->path);
	vm_kfree(current->process->envp);
	vm_kfree(current->process->argv);

	current->process->path = kpath;

	if (spawn->parent != NULL) {
		hal_cpuDisableInterrupts();
		current->kstack = current->execkstack;
		_hal_cpuSetKernelStack(current->kstack + current->kstacksz);

		args[0] = (arg_t)current;
		/* parasoft-suppress-next-line MISRAC2012-RULE_11_1 "Function can accept two different types of first argument" */
		hal_jmp(process_execve, current->kstack + current->kstacksz, NULL, 1, args);
	}
	else {
		(void)process_execve(current);
	}
	/* Not reached */

	return 0;
}


int proc_sigpost(int pid, int sig)
{
	process_t *p;
	int err = -EINVAL;

	(void)proc_lockSet(&process_common.lock);
	p = lib_treeof(process_t, idlinkage, lib_idtreeFind(&process_common.id, pid));
	if (p != NULL) {
		err = threads_sigpost(p, NULL, sig);
	}
	(void)proc_lockClear(&process_common.lock);

	return err;
}


int _process_init(vm_map_t *kmap, vm_object_t *kernel)
{
	process_common.kmap = kmap;
	process_common.first = NULL;
	process_common.kernel = kernel;
	process_common.idcounter = 1;
	process_common.idwrapped = 0;
	(void)proc_lockInit(&process_common.lock, &proc_lockAttrDefault, "process.common");
	lib_idtreeInit(&process_common.id);

	(void)hal_exceptionsSetHandler(EXC_DEFAULT, process_exception);
	(void)hal_exceptionsSetHandler(EXC_UNDEFINED, process_illegal);
	return EOK;
}


void process_getName(const process_t *process, char *buf, size_t sz)
{
	int argc;
	size_t len = 0, space;
	char *sbuf;

	if (buf == NULL || sz == 0U) {
		return;
	}

	if (process->path != NULL) {
		space = sz;
		sbuf = buf;

		if (process->argv != NULL) {
			for (argc = 0; process->argv[argc] != NULL; ++argc) {
				if (space == 0U) {
					break;
				}
				len = min(hal_strlen(process->argv[argc]) + 1U, space);
				hal_memcpy(sbuf, process->argv[argc], len);
				sbuf[len - 1U] = ' ';
				sbuf += len;
				space -= len;
			}
			*(sbuf - 1) = '\0';
		}
		else {
			len = hal_strlen(process->path) + 1U;
			hal_memcpy(buf, process->path, min(space, len));
		}

		buf[sz - 1U] = '\0';
	}
	else {
		buf[0] = '\0';
	}
}
