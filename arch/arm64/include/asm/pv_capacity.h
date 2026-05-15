/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Paravirtualized CPU capacity shared page.
 *
 * One 4KB page per vCPU shared between KVM host and guest.
 * Host writes capacity before each VM entry; guest reads
 * zero-cost via READ_ONCE() — no VM exit, no tick overhead.
 *
 * capacity == 0 means uninitialized; guest falls back to
 * topology_get_cpu_scale() or SCHED_CAPACITY_SCALE.
 */
#ifndef _ASM_ARM64_PV_CAPACITY_H
#define _ASM_ARM64_PV_CAPACITY_H

#include <linux/types.h>

struct pv_capacity {
	u32 capacity;			/* [0, 1024] normalized */
	u32 reserved[1023];		/* 4KB page, future extensible */
};

#ifdef CONFIG_PARAVIRT
unsigned long pv_capacity_get(int cpu);
int __init pv_capacity_init(void);
#else
static inline unsigned long pv_capacity_get(int cpu) { return 0; }
static inline int pv_capacity_init(void) { return 0; }
#endif

#endif /* _ASM_ARM64_PV_CAPACITY_H */