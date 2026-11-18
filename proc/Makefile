#
# Makefile for phoenix-rtos-kernel/proc
#
# Copyright 2020 Phoenix Systems
# Author: Pawel Pisarczyk
#

OBJS += $(addprefix $(PREFIX_O)proc/, proc.o threads.o process.o name.o resource.o mutex.o cond.o userintr.o ports.o schedprof.o)

ifneq (, $(findstring NOMMU, $(CPPFLAGS)))
        OBJS += $(PREFIX_O)proc/msg-nommu.o
else
        OBJS += $(PREFIX_O)proc/msg.o
endif

ifeq ($(DEBUG_THREADS),1)
  CPPFLAGS += -DDEBUG_THREADS
endif

# Scheduler hot-path profiling (analysis only): SCHED_PROF=1 or SCHED_PROF=2
ifneq ($(SCHED_PROF),)
  CPPFLAGS += -DSCHED_PROF=$(SCHED_PROF)
endif
