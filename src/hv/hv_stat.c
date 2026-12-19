/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * What the traps of the guest cost: how often each core came into EL2 for each class of trap,
 * how long it stayed there, and how long it had the hypervisor lock meanwhile.
 *
 * Only with a host (SiliconNT docs/design/dev-mode.md). The system counter is read on the way
 * into EL2 and on the way out (hv_asm.S), and what was counted leaves over USB with
 * hv_report(). Without a host nothing would print it, so nothing is counted: the way in and the
 * way out test hv_stat_on and read no counter.
 */

#include "hv.h"
#include "adt.h"
#include "cpu_regs.h"
#include "malloc.h"
#include "smp.h"
#include "utils.h"

/* Set in hv_stat_init(), before the guest runs; hv_asm.S reads it as a byte */
bool hv_stat_on;

static const char *const class_names[HV_STAT_CLASSES] = {
    [HV_STAT_NONE] = "outside a trap",
    [HV_STAT_WFI] = "WFI",
    [HV_STAT_SGI] = "ICC_SGI1R_EL1",
    [HV_STAT_DBG] = "debug registers",
    [HV_STAT_SYSREG] = "other system registers",
    [HV_STAT_GIC] = "GIC registers",
    [HV_STAT_XTRACK_READ] = "read of code",
    [HV_STAT_XTRACK_WRITE] = "store into code",
    [HV_STAT_XTRACK_SCAN] = "scan of code",
    [HV_STAT_PSCI] = "PSCI",
    [HV_STAT_PMU] = "PMU hvc",
    [HV_STAT_IRQ] = "IRQ",
    [HV_STAT_FIQ_FAST] = "FIQ, fast path",
    [HV_STAT_FIQ_SLOW] = "FIQ, slow path",
    [HV_STAT_SERROR] = "SError",
    [HV_STAT_OTHER] = "other",
};

struct hv_stat_of_class {
    u64 traps;
    u64 ticks;      // in EL2, in ticks of the system counter
    u64 longest;    // the longest stay
    u64 locks;      // times the hypervisor lock was taken
    u64 lock_ticks; // with the lock
};

/* Only touched by the core it belongs to */
struct hv_stat_pcpu {
    u64 entered;    // when the core came into EL2
    u64 away;       // of the time since then, what it waited for the guest (hv_stat_away())
    u64 lock_since; // when it took the lock
    enum hv_stat_class class;
    struct hv_stat_of_class of[HV_STAT_CLASSES];
} ALIGNED(64);

/* smp_max_cpus of them, as clusters, from the first hv_stat_init() */
static struct hv_stat_pcpu *stat_pcpu;

/*
 * The register of each cluster that says which p-state is asked for, as it was before the guest
 * ran. It is 0x100000 below what acc-impl-reg of the cores of the cluster gives, at 0x20020: so
 * it is for every chip of src/cpufreq.c whose device tree is known (M1 to M3), and the M4 Pro
 * there has its clusters where the M4's acc-impl-reg puts them. The p-state is the low 5 bits
 * on all of them (CLUSTER_PSTATE_DESIRED1 there).
 */
#define ACC_IMPL_TO_PSTATE (0x20020 - 0x100000)
#define PSTATE_DESIRED     GENMASK(4, 0)

struct hv_stat_cluster {
    u64 acc_impl; // acc-impl-reg of its cores
    u64 pstate;   // the register
};

static struct hv_stat_cluster *clusters;
static int nr_clusters;

/* What 1024 reads of the system counter in a row took, in ticks */
static u64 counter_cost;

static void hv_stat_read_clusters(void)
{
    int node = adt_path_offset(adt, "/cpus");

    nr_clusters = 0;
    if (node < 0)
        return;

    ADT_FOREACH_CHILD(adt, node)
    {
        u64 reg[2];
        int i;

        if (ADT_GETPROP_ARRAY(adt, node, "acc-impl-reg", reg) != sizeof(reg))
            continue;
        for (i = 0; i < nr_clusters; i++)
            if (clusters[i].acc_impl == reg[0])
                break;
        if (i < nr_clusters || nr_clusters == smp_max_cpus)
            continue;
        clusters[nr_clusters].acc_impl = reg[0];
        clusters[nr_clusters].pstate = read64(reg[0] + ACC_IMPL_TO_PSTATE);
        nr_clusters++;
    }
}

/* On the boot core, from hv_init(), before any core is in the guest and without the lock */
void hv_stat_init(void)
{
    if (!stat_pcpu) {
        stat_pcpu = memalign(64, smp_max_cpus * sizeof(*stat_pcpu));
        clusters = calloc(smp_max_cpus, sizeof(*clusters));
    }
    for (int cpu = 0; cpu < smp_max_cpus; cpu++)
        stat_pcpu[cpu] = (struct hv_stat_pcpu){0};

    hv_stat_on = hv_has_host();
    if (!hv_stat_on)
        return;

    hv_stat_read_clusters();

    u64 start = mrs(CNTPCT_EL0);
    u64 end = start;

    for (int i = 0; i < 1024; i++)
        end = mrs(CNTPCT_EL0);
    counter_cost = end - start;
}

/* From _hv_entry of hv_asm.S, with hv_stat_on: this core came into EL2 at now */
void hv_stat_enter(u64 now)
{
    stat_pcpu[mrs(TPIDR_EL2)].entered = now;
}

/* From _hv_return and _hv_gexit of hv_asm.S, with hv_stat_on: this core goes back at now */
void hv_stat_leave(u64 now)
{
    struct hv_stat_pcpu *p = &stat_pcpu[mrs(TPIDR_EL2)];
    struct hv_stat_of_class *c = &p->of[p->class];
    u64 ticks = now - p->entered - p->away;

    c->traps++;
    c->ticks += ticks;
    if (ticks > c->longest)
        c->longest = ticks;
    p->away = 0;
    p->class = HV_STAT_NONE;
}

/*
 * What this core is in EL2 for. The handlers say it as they find out, the last word counts:
 * the whole stay, and the lock while it lasted, go to that class.
 */
void hv_stat_class(enum hv_stat_class class)
{
    stat_pcpu[mrs(TPIDR_EL2)].class = class;
}

/* This core spent ticks waiting, as the guest asked it to (WFI): not a cost of the trap */
void hv_stat_away(u64 ticks)
{
    stat_pcpu[mrs(TPIDR_EL2)].away += ticks;
}

/* This core has taken the hypervisor lock */
void hv_stat_locked(void)
{
    if (hv_stat_on)
        stat_pcpu[mrs(TPIDR_EL2)].lock_since = mrs(CNTPCT_EL0);
}

/* This core is about to let go of the hypervisor lock */
void hv_stat_unlocked(void)
{
    if (!hv_stat_on)
        return;

    struct hv_stat_pcpu *p = &stat_pcpu[mrs(TPIDR_EL2)];
    struct hv_stat_of_class *c = &p->of[p->class];

    c->locks++;
    c->lock_ticks += mrs(CNTPCT_EL0) - p->lock_since;
}

/* Without the overflow of ticks * unit that a day of ticks would give */
static u64 ticks_to(u64 ticks, u64 unit, u64 freq)
{
    return ticks / freq * unit + ticks % freq * unit / freq;
}

/*
 * For the log, called with the hypervisor lock held and every core out of the guest. The trap
 * that this core is in now is not in it.
 */
void hv_stat_report(void)
{
    u64 freq = mrs(CNTFRQ_EL0);

    if (!hv_stat_on)
        return;

    printf("HV: stat: 1024 reads of the system counter take %ld ns\n",
           ticks_to(counter_cost, 1000000000, freq));

    for (int i = 0; i < nr_clusters; i++)
        printf("HV: stat: the cluster with acc-impl-reg 0x%lx was asked for p-state %ld before "
               "the guest (register 0x%lx)\n",
               clusters[i].acc_impl, FIELD_GET(PSTATE_DESIRED, clusters[i].pstate),
               clusters[i].pstate);

    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        for (int class = 0; class < HV_STAT_CLASSES; class++) {
            struct hv_stat_of_class *c = &stat_pcpu[cpu].of[class];

            if (!c->traps && !c->locks)
                continue;
            printf("HV: stat: CPU %d, %s: %ld traps, %ld us in EL2, longest %ld ns; took the "
                   "lock %ld times, %ld us with it\n",
                   cpu, class_names[class], c->traps, ticks_to(c->ticks, 1000000, freq),
                   ticks_to(c->longest, 1000000000, freq), c->locks,
                   ticks_to(c->lock_ticks, 1000000, freq));
        }
    }
}
