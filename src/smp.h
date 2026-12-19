/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef __SMP_H__
#define __SMP_H__

#include "smp_asm.h"
#include "types.h"
#include "utils.h"

/*
 * One more than the highest cpu-id of the device tree, from smp_init() on, 0 before: the CPU
 * indices go from 0 to below this, and each per-CPU array of m1n1 has this many slots.
 */
extern int smp_max_cpus;

extern u8 secondary_stacks_el3[MAX_EL3_CPUS][SECONDARY_STACK_SIZE];

void smp_secondary_entry(void);
void smp_secondary_prep_el3(void);
void smp_boot_cpu_wait(bool (*more)(void));

int smp_init(void);
void smp_start_secondaries(void);
bool smp_start_secondary(int cpu);
const char *smp_try_start(int cpu);
void smp_stop_secondaries(bool deep_sleep);

#define smp_call0(i, f)          smp_call4(i, f, 0, 0, 0, 0)
#define smp_call1(i, f, a)       smp_call4(i, f, a, 0, 0, 0)
#define smp_call2(i, f, a, b)    smp_call4(i, f, a, b, 0, 0)
#define smp_call3(i, f, a, b, c) smp_call4(i, f, a, b, c, 0)

bool smp_call4(int cpu, void *func, u64 arg0, u64 arg1, u64 arg2, u64 arg3);

u64 smp_wait(int cpu);

/* A deadline of smp_call4_until() and smp_wait_until() that never comes */
#define SMP_NO_DEADLINE UINT64_MAX

bool smp_call4_until(int cpu, void *func, u64 arg0, u64 arg1, u64 arg2, u64 arg3, u64 deadline);
bool smp_wait_until(int cpu, u64 deadline);

bool smp_is_alive(int cpu);
bool smp_is_idle(int cpu);
u64 smp_call_count(int cpu);
u64 smp_current_call(int cpu);
bool smp_has_cpu(int cpu);
uint64_t smp_get_mpidr(int cpu);
u64 smp_get_clidr(int cpu);
u8 *smp_secondary_stack(int cpu);
void smp_shared_heap(u64 *base, u64 *size);
u64 smp_get_release_addr(int cpu);
void smp_set_wfe_mode(bool new_mode);
void smp_send_ipi(int cpu);

static inline int smp_id(void)
{
    if (in_el3())
        return mrs(TPIDR_EL3);
    else if (in_el2())
        return mrs(TPIDR_EL2);
    else
        return mrs(TPIDR_EL1);
}

extern int boot_cpu_idx;
#endif
