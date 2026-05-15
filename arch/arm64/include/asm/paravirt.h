/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_ARM64_PARAVIRT_H
#define _ASM_ARM64_PARAVIRT_H

#ifdef CONFIG_PARAVIRT

int __init pv_time_init(void);

int __init pv_capacity_init(void);
unsigned long pv_capacity_get(int cpu);

#else

#define pv_time_init() do {} while (0)
#define pv_capacity_init() do {} while (0)
static inline unsigned long pv_capacity_get(int cpu) { return 0; }

#endif // CONFIG_PARAVIRT

#endif
