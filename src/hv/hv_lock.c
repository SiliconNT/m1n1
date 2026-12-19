/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * The big hypervisor lock: an MCS queue lock, so that the cores get it in the order they asked
 * for it. With the lock that lets whoever gets there first win, the efficiency cores did not get
 * it for as long as the guest kept the performance cores busy (SiliconNT docs/findings/0232).
 *
 * Every core has a node of its own. A core that wants the lock puts itself at the tail of the
 * queue, tells the core ahead of it, if there is one, that it is next, and waits on its own node
 * until that core hands the lock over. Handing it over touches the next core's node only.
 *
 * A core never takes the lock again while it has it.
 */

#include "hv.h"
#include "assert.h"
#include "cpu_regs.h"
#include "malloc.h"
#include "smp.h"
#include "string.h"
#include "utils.h"

struct hv_lock_node {
    u32 next;    // the core queued behind this one plus 1, 0 while there is none
    u32 waiting; // not 0 until the core ahead hands the lock over
} ALIGNED(64);

static struct {
    u32 tail;  // the last core in the queue plus 1, 0 when no core has the lock
    int owner; // the core that has the lock, -1 when none has it
} big_lock ALIGNED(64) = {0, -1};

/* smp_max_cpus of them, as lock_wait, from the first hv_lock_init() */
static struct hv_lock_node *nodes;

/*
 * How long each core waited for the lock, since hv_init(). Written only by its own core; the
 * others read since, hv_lock_wait_began().
 */
struct hv_lock_wait {
    u64 takes;
    u64 ticks;   // waiting, in ticks of the system counter
    u64 longest; // the longest wait
    u64 since;   // when the wait going on now began, 0 when the core is not waiting
} ALIGNED(64);

static struct hv_lock_wait *lock_wait;

/*
 * How long a core waits for the lock before it calls stuck(), unless the core that has it holds
 * it long on purpose (SiliconNT docs/design/stop-guest.md). Longer than STUCK_US: when the core
 * that has it waits for the console or USB, that wait tells first what it is stuck on.
 */
#define HV_LOCK_STUCK_US (20 * 1000 * 1000)

/*
 * The core that has the lock holds it long on purpose (hv_lock_hold_long()), until it lets go of
 * it: the cores waiting for it wait on without a limit.
 */
static bool held_long;

/* On the boot core, from hv_init(), before any core is in the guest */
void hv_lock_init(void)
{
    if (!nodes) {
        nodes = memalign(64, smp_max_cpus * sizeof(*nodes));
        memset(nodes, 0, smp_max_cpus * sizeof(*nodes));
        lock_wait = memalign(64, smp_max_cpus * sizeof(*lock_wait));
    }
    for (int cpu = 0; cpu < smp_max_cpus; cpu++)
        lock_wait[cpu] = (struct hv_lock_wait){0};
}

/*
 * Sleep until the core ahead clears *waiting, or until the system counter is past deadline:
 * false then. LDAXR arms the exclusive monitor on it, and the store of the core ahead clears
 * the monitor, which sets the event register (Arm DDI 0487 M.d D1.7.1.1): a store between the
 * load and the WFE is not slept through. The event stream of the system counter (hv_wfi_init())
 * ends each WFE within 100 us, so the deadline is seen too.
 */
static bool hv_lock_wait_turn(u32 *waiting, u64 deadline)
{
    u32 tmp;
    u64 now;

    __asm__ volatile("1:\n"
                     "\tldaxr\t%w0, %2\n"
                     "\tcbz\t%w0, 2f\n"
                     "\tmrs\t%1, cntpct_el0\n"
                     "\tcmp\t%1, %3\n"
                     "\tb.hs\t2f\n"
                     "\twfe\n"
                     "\tb\t1b\n"
                     "2:"
                     : "=&r"(tmp), "=&r"(now)
                     : "Q"(*waiting), "r"(deadline)
                     : "memory", "cc");
    return !tmp;
}

/* This core at the tail of the queue. False if no core is ahead of it: the lock is its own. */
static bool hv_lock_queue(int cpu)
{
    struct hv_lock_node *me = &nodes[cpu];

    lock_wait[cpu].since = mrs(CNTPCT_EL0);
    me->next = 0;
    me->waiting = 1;
    /* Release: the core ahead sees the node as set above once it sees this core behind it */
    u32 ahead = __atomic_exchange_n(&big_lock.tail, cpu + 1, __ATOMIC_ACQ_REL);
    if (!ahead)
        return false;
    __atomic_store_n(&nodes[ahead - 1].next, cpu + 1, __ATOMIC_RELEASE);
    return true;
}

/*
 * The lock is this core's: count how long it waited for it. Whether the cores keep each other
 * waiting is measured (SiliconNT docs/findings/0100), and where a core is waiting now can be
 * told from another one.
 */
static void hv_lock_got(int cpu)
{
    struct hv_lock_wait *w = &lock_wait[cpu];

    __atomic_store_n(&big_lock.owner, cpu, __ATOMIC_RELAXED);

    u64 ticks = mrs(CNTPCT_EL0) - w->since;

    w->takes++;
    w->ticks += ticks;
    if (ticks > w->longest)
        w->longest = ticks;
    w->since = 0;
    hv_stat_locked();
}

/* Take the lock, with stuck() every HV_LOCK_STUCK_US that go by without it */
void hv_lock(void)
{
    int cpu = smp_id();

    if (hv_lock_queue(cpu)) {
        while (!hv_lock_wait_turn(&nodes[cpu].waiting, timeout_calculate(HV_LOCK_STUCK_US)))
            if (!__atomic_load_n(&held_long, __ATOMIC_RELAXED))
                stuck("the hypervisor lock, which CPU %d has", hv_lock_owner());
    }
    hv_lock_got(cpu);
}

/*
 * hv_lock(), but false once the system counter is past deadline without the lock. The core stays
 * in the queue then, and the lock is handed to it in its turn: for a core that never lets it go
 * again (hv_stuck() of hv.c).
 */
bool hv_lock_until(u64 deadline)
{
    int cpu = smp_id();

    if (hv_lock_queue(cpu) && !hv_lock_wait_turn(&nodes[cpu].waiting, deadline))
        return false;
    hv_lock_got(cpu);
    return true;
}

/*
 * The core that has the lock holds it long on purpose from now on, until it lets go of it: it
 * talks to the host, or has stopped the guest.
 */
void hv_lock_hold_long(void)
{
    __atomic_store_n(&held_long, true, __ATOMIC_RELAXED);
}

/* Whether this core has the lock or is queued for it */
bool hv_lock_held_or_queued(void)
{
    int cpu = smp_id();

    return hv_lock_owner() == cpu || __atomic_load_n(&lock_wait[cpu].since, __ATOMIC_RELAXED);
}

/* Take the lock if no core has it or is queued for it, without waiting */
bool hv_try_lock(void)
{
    int cpu = smp_id();
    u32 nobody = 0;

    nodes[cpu].next = 0;
    /* Release: a core that queues behind this one must not have its place overwritten by the 0 */
    if (!__atomic_compare_exchange_n(&big_lock.tail, &nobody, cpu + 1, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED))
        return false;
    __atomic_store_n(&big_lock.owner, cpu, __ATOMIC_RELAXED);
    hv_stat_locked();
    return true;
}

void hv_unlock(void)
{
    int cpu = smp_id();
    struct hv_lock_node *me = &nodes[cpu];

    assert(__atomic_load_n(&big_lock.owner, __ATOMIC_RELAXED) == cpu);
    hv_stat_unlocked();
    __atomic_store_n(&held_long, false, __ATOMIC_RELAXED);
    __atomic_store_n(&big_lock.owner, -1, __ATOMIC_RELAXED);

    u32 next = __atomic_load_n(&me->next, __ATOMIC_ACQUIRE);
    if (!next) {
        u32 mine = cpu + 1;

        if (__atomic_compare_exchange_n(&big_lock.tail, &mine, 0, false, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED))
            return;
        /* Another core has put itself at the tail, and is about to tell this one */
        while (!(next = __atomic_load_n(&me->next, __ATOMIC_ACQUIRE)))
            ;
    }
    __atomic_store_n(&nodes[next - 1].waiting, 0, __ATOMIC_RELEASE);
}

/* The core that has the lock, -1 if none has it. For the log, from any core. */
int hv_lock_owner(void)
{
    return __atomic_load_n(&big_lock.owner, __ATOMIC_RELAXED);
}

/*
 * When this core began to wait for the lock, in ticks of the system counter, 0 if it is not
 * waiting for it. For the log, from any core.
 */
u64 hv_lock_wait_began(int cpu)
{
    return __atomic_load_n(&lock_wait[cpu].since, __ATOMIC_RELAXED);
}

/* What each core waited for the lock, for the log. Called with the lock held. */
void hv_lock_report(void)
{
    u64 freq = mrs(CNTFRQ_EL0);

    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        struct hv_lock_wait *w = &lock_wait[cpu];

        if (!w->takes)
            continue;
        printf("HV: lock: CPU %d took the hypervisor lock %ld times, %ld us waiting for it in "
               "all, longest %ld us\n",
               cpu, w->takes, w->ticks * 1000000 / freq, w->longest * 1000000 / freq);
    }
}
