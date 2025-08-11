#
# Makefile for phoenix-rtos-kernel/coredump
#
# Copyright 2026 Phoenix Systems
# Author: Jakub Klimek
#

COREDUMP_SUPPORT ?= n

ifeq ($(COREDUMP_SUPPORT),y)
	CPPFLAGS += -DCOREDUMP_SUPPORT
	OBJS += $(addprefix $(PREFIX_O)coredump/, coredump.o)
endif
