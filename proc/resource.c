/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Process resources
 *
 * Copyright 2017, 2018 Phoenix Systems
 * Author: Pawel Pisarczyk, Aleksander Kaminski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/hal.h"
#include "include/errno.h"
#include "lib/lib.h"
#include "threads.h"
#include "resource.h"
#include "name.h"
#include "userintr.h"

#define RESOURCE_ID_MIN 1


int resource_alloc(process_t *process, resource_t *r)
{
	int id;

	r->refs = 2;

	(void)proc_lockSet(&process->lock);
	id = lib_idtreeAlloc(&process->resources, &r->linkage, RESOURCE_ID_MIN);
	(void)proc_lockClear(&process->lock);

	return id;
}


resource_t *resource_get(process_t *process, int id)
{
	resource_t *r;

	(void)proc_lockSet(&process->lock);
	r = lib_treeof(resource_t, linkage, lib_idtreeFind(&process->resources, id));
	if (r != NULL) {
		(void)lib_atomicIncrement(&r->refs);
	}
	(void)proc_lockClear(&process->lock);

	return r;
}


int resource_put(process_t *process, resource_t *r)
{
	return lib_atomicDecrement(&r->refs);
}


static resource_t *resource_remove(process_t *process, int id)
{
	resource_t *r;

	(void)proc_lockSet(&process->lock);
	r = lib_treeof(resource_t, linkage, lib_idtreeFind(&process->resources, id));
	if (r != NULL) {
		lib_idtreeRemove(&process->resources, &r->linkage);
	}
	(void)proc_lockClear(&process->lock);

	return r;
}


static void proc_resourcePut(resource_t *r)
{
	switch (r->type) {
		case rtInth:
			userintr_put(r->payload.userintr);
			break;

		default:
			LIB_ASSERT(0, "invalid resource type %d", (int)r->type);
			break;
	}
}


int proc_resourceDestroy(process_t *process, int id)
{
	resource_t *r;

	r = resource_remove(process, id);
	if (r == NULL) {
		return -EINVAL;
	}

	proc_resourcePut(r);

	return EOK;
}


void proc_resourcesDestroy(process_t *process)
{
	resource_t *r;

	for (;;) {
		(void)proc_lockSet(&process->lock);
		r = lib_treeof(resource_t, linkage, lib_idtreeMinimum(process->resources.root));
		if (r == NULL) {
			(void)proc_lockClear(&process->lock);
			break;
		}

		lib_idtreeRemove(&process->resources, &r->linkage);
		(void)proc_lockClear(&process->lock);

		proc_resourcePut(r);
	}
}


void _resource_init(process_t *process)
{
	lib_idtreeInit(&process->resources);
}
