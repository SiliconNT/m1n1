/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "smp.h"
#include "adt.h"
#include "aic.h"
#include "aic_regs.h"
#include "cpu_regs.h"
#include "heapblock.h"
#include "malloc.h"
#include "memory.h"
#include "pmgr.h"
#include "soc.h"
#include "string.h"
#include "types.h"
#include "utils.h"

#define CPU_START_OFF_S5L8960X 0x30000
#define CPU_START_OFF_S8000    0xd4000
#define CPU_START_OFF_T8103    0x54000
#define CPU_START_OFF_T8112    0x34000
#define CPU_START_OFF_T6020    0x28000
#define CPU_START_OFF_T6031    0x88000

#define CPU_REG_CORE    GENMASK(7, 0)
#define CPU_REG_CLUSTER GENMASK(10, 8)
#define CPU_REG_DIE     GENMASK(14, 11)

#define SMP_SHARED __attribute__((section(".data.smp_shared")))

#define RVBAR_LOCK BIT(0)
#define RVBAR_ADDR GENMASK(47, 12)

struct spin_table {
    u64 mpidr;
    u64 flag;
    u64 target;
    u64 args[4];
    u64 retval;
    u64 clidr; // CLIDR_EL1 as the CPU has read it, with mpidr
};

void *_reset_stack SMP_SHARED;
void *_reset_stack_el1 SMP_SHARED;

#define DUMMY_STACK_SIZE 0x1000
u8 dummy_stack[DUMMY_STACK_SIZE];     // Highest EL
u8 dummy_stack_el1[DUMMY_STACK_SIZE]; // EL1 stack if EL3 exists

u8 secondary_stacks_el3[MAX_EL3_CPUS][SECONDARY_STACK_SIZE] ALIGNED(0x4000);

static bool wfe_mode SMP_SHARED = false;

static int target_cpu SMP_SHARED;

struct cpu_info {
    bool valid;
    u8 die;
    u8 cluster;
    u8 core;
    u64 impl_reg;
};

static bool smp_initialized = false;
static u64 cpu_start_base;

// Used from start.S to find the correct stack after the first entry
struct smp_reset_stack {
    u64 mpidr;
    u64 stack;
};

/*
 * The per-CPU state below has smp_max_cpus slots and comes from the heap, in smp_init(). That
 * runs before mmu_init() and before any other CPU runs m1n1, and none of these pointers changes
 * after: a CPU that reads them with its MMU off, as start.S does, finds them in memory.
 *
 * What CPUs share while some of them run with the MMU off and others with it on, smp_reset_stacks
 * and the spin tables, is in pages of its own, from shared_base for shared_size bytes. mmu_init()
 * maps them as it maps .data.smp_shared, never through the caches (smp_shared_heap()).
 */
int smp_max_cpus;
static u8 *secondary_stacks; // SECONDARY_STACK_SIZE for each CPU
static int *cpu_nodes;
static struct cpu_info *cpu_info;
struct smp_reset_stack *smp_reset_stacks;
static struct spin_table *spin_table;
static u64 shared_base, shared_size;

extern u8 _vectors_start[0];
extern u8 _stack_bot[0];
int boot_cpu_idx SMP_SHARED = -1;
u64 boot_cpu_mpidr SMP_SHARED = 0;

/* What another CPU has left for this one to do, smp_call4() */
static void smp_take_call(struct spin_table *me, u64 target)
{
    sysop("dmb sy");
    me->flag++;
    sysop("dmb sy");
    me->retval = ((u64 (*)(u64 a, u64 b, u64 c, u64 d))target)(me->args[0], me->args[1],
                                                               me->args[2], me->args[3]);
    sysop("dmb sy");
    me->target = 0;
    sysop("dmb sy");
}

void smp_secondary_entry(void)
{
    u64 mpidr = mrs(MPIDR_EL1) & 0xFFFFFF;
    int index = target_cpu;

    // target_cpu identifies us during the initial start handshake, but may
    // be stale on an RVBAR re-entry after deep wfi
    for (int i = 0; i < smp_max_cpus; i++) {
        if (smp_reset_stacks[i].mpidr == mpidr) {
            index = i;
            break;
        }
    }

    smp_reset_stacks[index].stack = (u64)smp_secondary_stack(index) + SECONDARY_STACK_SIZE;
    smp_reset_stacks[index].mpidr = mpidr;
    sysop("dsb sy");

    struct spin_table *me = &spin_table[index];

    if (in_el2())
        msr(TPIDR_EL2, index);
    else
        msr(TPIDR_EL1, index);

    printf("  Index: %d (table: %p)\n\n", index, me);

    me->mpidr = mpidr;
    me->clidr = mrs(CLIDR_EL1);

    sysop("dmb sy");
    me->flag++;
    sysop("dmb sy");
    u64 target;
    if (!cpu_features->fast_ipi)
        aic_write(AIC_IPI_MASK_SET, AIC_IPI_SELF); // we only use the "other" IPI

    while (1) {
        while (!(target = me->target)) {
            if (wfe_mode) {
                sysop("wfe");
            } else {
                deep_wfi();

                if (cpu_features->fast_ipi) {
                    msr(SYS_IMP_APL_IPI_SR_EL1, 1);
                } else {
                    aic_ack(); // Actually read IPI reason
                    aic_write(AIC_IPI_ACK, AIC_IPI_OTHER);
                    aic_write(AIC_IPI_MASK_CLR, AIC_IPI_OTHER);
                }
            }
            sysop("isb");
        }
        smp_take_call(me, target);
    }
}

/*
 * The boot CPU waits for the others to call something on it, as they do above, for as long as
 * more() says so, which is asked before it sleeps and after each call. In the meantime it is one
 * of the CPUs that smp_is_alive(), smp_call4() and smp_wait() are for. Whoever ends this, so that
 * more() says no, has to see to it that nobody calls anything any more, and send an event.
 */
void smp_boot_cpu_wait(bool (*more)(void))
{
    struct spin_table *me = &spin_table[boot_cpu_idx];
    u64 target;

    me->flag = 1;
    sysop("dsb sy");

    while (more()) {
        target = me->target;
        if (target)
            smp_take_call(me, target);
        else
            sysop("wfe");
        sysop("isb");
    }

    me->flag = 0;
    sysop("dsb sy");
}

void smp_secondary_prep_el3(void)
{
    msr(TPIDR_EL3, target_cpu);
    return;
}

static void smp_start_cpu(int index, const struct cpu_info *cpu)
{
    int i;

    if (has_el3() && index >= MAX_EL3_CPUS)
        return;

    if (spin_table[index].flag)
        return;

    if (!cpu_features->apple_sysregs_unlocked &&
        (read64(cpu->impl_reg) & RVBAR_ADDR) != (u64)_vectors_start) {
        printf("Failed! \n    RVBAR (=0x%lx) is locked and differs from entry point (=0x%lx)\n",
               read64(cpu->impl_reg) & RVBAR_ADDR, (u64)_vectors_start);
    }

    printf("Starting CPU %d (%d:%d:%d)... ", index, cpu->die, cpu->cluster, cpu->core);

    memset(&spin_table[index], 0, sizeof(struct spin_table));

    target_cpu = index;
    if (has_el3()) {
        _reset_stack = secondary_stacks_el3[index] + SECONDARY_STACK_SIZE;    // EL3
        _reset_stack_el1 = smp_secondary_stack(index) + SECONDARY_STACK_SIZE; // EL1
    } else
        _reset_stack = smp_secondary_stack(index) + SECONDARY_STACK_SIZE;

    sysop("dsb sy");

    if (cpu_features->apple_sysregs_unlocked) {
        // This also clears RVBAR_LOCK, so that HV can set RVBAR later when the core is running
        write64(cpu->impl_reg, (u64)_vectors_start);
    }

    u64 start_base = cpu_start_base + cpu->die * PMGR_DIE_OFFSET;

    // Some kind of system level startup/status bit
    // Without this, IRQs don't work
    write32(start_base + 0x4, 1 << (4 * cpu->cluster + cpu->core));

    // Actually start the core
    write32(start_base + 0x8 + 4 * cpu->cluster, 1 << cpu->core);

    for (i = 0; i < 100; i++) {
        sysop("dmb ld");
        if (spin_table[index].flag)
            break;
        udelay(1000);
    }

    if (i >= 100)
        printf("Failed!\n");
    else
        printf("  Started.\n");

    _reset_stack = dummy_stack + DUMMY_STACK_SIZE;
    _reset_stack_el1 = dummy_stack_el1 + DUMMY_STACK_SIZE;
}

static void smp_stop_cpu(int index, const struct cpu_info *cpu, bool deep_sleep)
{
    int i;

    if (!spin_table[index].flag)
        return;

    printf("Stopping CPU %d (%d:%d:%d)... ", index, cpu->die, cpu->cluster, cpu->core);

    u64 start_base = cpu_start_base + cpu->die * PMGR_DIE_OFFSET;

    // Request CPU stop
    write32(start_base + 0x0, 1 << (4 * cpu->cluster + cpu->core));

    u64 dsleep = deep_sleep;
    // Put the CPU to sleep
    if (!smp_call1(index, cpu_sleep, dsleep)) {
        printf("  Busy with a call it is not done with, not stopped.\n");
        return;
    }

    // If going into deep sleep, powering off the last core in a cluster kills our register
    // access, so just wait a bit.
    if (deep_sleep) {
        udelay(10000);
        printf("  Presumed stopped.\n");
        memset(&spin_table[index], 0, sizeof(struct spin_table));
        return;
    }

    // Check that it actually shut down
    for (i = 0; i < 50; i++) {
        sysop("dmb ld");
        if (!(read64(cpu->impl_reg + 0x100) & 0xff))
            break;
        udelay(1000);
    }

    if (i >= 50) {
        printf("Failed!\n");
    } else {
        printf("  Stopped.\n");

        memset(&spin_table[index], 0, sizeof(struct spin_table));
    }
}

/* The index of a CPU node of /cpus: its "cpu-id", or its "reg" where it has none. -1 if neither. */
static int cpu_node_index(int node)
{
    u32 cpu_id;

    if (ADT_GETPROP(adt, node, "cpu-id", &cpu_id) < 0)
        if (ADT_GETPROP(adt, node, "reg", &cpu_id) < 0)
            return -1;
    return cpu_id;
}

/* smp_max_cpus from the CPU nodes of /cpus, and the per-CPU state for that many (see above) */
static void smp_alloc(int cpus)
{
    size_t page = get_page_size();
    int node = cpus;

    ADT_FOREACH_CHILD(adt, node)
    {
        int index = cpu_node_index(node);

        if (index >= smp_max_cpus)
            smp_max_cpus = index + 1;
    }

    secondary_stacks = heapblock_alloc_aligned(smp_max_cpus * SECONDARY_STACK_SIZE, SZ_16K);
    cpu_nodes = calloc(smp_max_cpus, sizeof(*cpu_nodes));
    cpu_info = calloc(smp_max_cpus, sizeof(*cpu_info));

    shared_size = ALIGN_UP(smp_max_cpus * (sizeof(*smp_reset_stacks) + sizeof(*spin_table)), page);
    shared_base = (u64)heapblock_alloc_aligned(shared_size, page);
    memset((void *)shared_base, 0, shared_size);
    smp_reset_stacks = (void *)shared_base;
    spin_table = (void *)(shared_base + smp_max_cpus * sizeof(*smp_reset_stacks));
    for (int i = 0; i < smp_max_cpus; i++)
        smp_reset_stacks[i].mpidr = ~0ULL;

    printf("SMP: room for CPUs 0 .. %d\n", smp_max_cpus - 1);
}

/* The pages of smp_reset_stacks and the spin tables, for mmu_init(): none before smp_init() */
void smp_shared_heap(u64 *base, u64 *size)
{
    *base = shared_base;
    *size = shared_size;
}

int smp_init(void)
{
    if (smp_initialized)
        return 0;

    int node = adt_path_offset(adt, "/cpus");
    if (node < 0) {
        printf("Error getting /cpus node\n");
        return -1;
    }
    smp_alloc(node);

    int pmgr_path[8];
    u64 pmgr_reg;
    u64 cpu_start_off;

    if (pmgr_adt_path_offset_trace(adt, pmgr_path) < 0) {
        printf("Error getting %s node\n", pmgr_name);
        return -1;
    }
    if (adt_get_reg(adt, pmgr_path, "reg", 0, &pmgr_reg, NULL) < 0) {
        printf("Error getting %s regs\n", pmgr_name);
        return -1;
    }

    int arm_io_node;
    if ((arm_io_node = adt_path_offset(adt, "/arm-io")) < 0) {
        printf("Error getting /arm-io node\n");
        return -1;
    }

    switch (chip_id) {
        case S5L8960X:
        case T7000:
        case T7001:
            cpu_start_off = CPU_START_OFF_S5L8960X;
            break;
        case S8000:
        case S8001:
        case S8003:
        case T8010:
        case T8011:
        case T8012:
        case T8015:
            cpu_start_off = CPU_START_OFF_S8000;
            break;
        case T8103:
        case T6000:
        case T6001:
        case T6002:
            cpu_start_off = CPU_START_OFF_T8103;
            break;
        case T8112:
        case T8122:
        case T8132:
        case T8140:
        case T8142:
        case T8152:
            cpu_start_off = CPU_START_OFF_T8112;
            break;
        case T6020:
        case T6021:
        case T6022:
            cpu_start_off = CPU_START_OFF_T6020;
            break;
        case T6030:
            cpu_start_off = CPU_START_OFF_T8112;
            break;
        case T6031:
        case T6032:
        case T6034:
        case T6040:
        case T6041:
        case T6050:
        case T6051:
            cpu_start_off = CPU_START_OFF_T6031;
            break;
        default:
            printf("CPU start offset is unknown for this SoC!\n");
            return -1;
    }

    ADT_FOREACH_CHILD(adt, node)
    {
        int index = cpu_node_index(node);

        if (index >= 0)
            cpu_nodes[index] = node;
    }

    /* The boot cpu id never changes once set */
    if (boot_cpu_idx == -1) {
        /* Figure out which CPU we are on by seeing which CPU is running */

        /* This seems silly but it's what XNU does */
        for (int i = 0; i < smp_max_cpus; i++) {
            int cpu_node = cpu_nodes[i];
            if (!cpu_node)
                continue;
            const char *state = adt_getprop(adt, cpu_node, "state", NULL);
            if (!state)
                continue;
            if (strcmp(state, "running") == 0) {
                boot_cpu_idx = i;
                boot_cpu_mpidr = mrs(MPIDR_EL1);
                if (in_el2())
                    msr(TPIDR_EL2, boot_cpu_idx);
                else
                    msr(TPIDR_EL1, boot_cpu_idx);
                break;
            }
        }
    }

    if (boot_cpu_idx == -1) {
        printf(
            "Could not find currently running CPU in cpu table, can't start other processors!\n");
        return -1;
    }

    spin_table[boot_cpu_idx].mpidr = mrs(MPIDR_EL1) & 0xFFFFFF;
    spin_table[boot_cpu_idx].clidr = mrs(CLIDR_EL1);
    smp_reset_stacks[boot_cpu_idx].stack = (u64)_stack_bot;
    smp_reset_stacks[boot_cpu_idx].mpidr = spin_table[boot_cpu_idx].mpidr;
    sysop("dsb sy");

    for (int i = 0; i < smp_max_cpus; i++) {
        int cpu_node = cpu_nodes[i];

        if (!cpu_node)
            continue;

        u32 reg;
        u64 cpu_impl_reg[2];
        if (ADT_GETPROP(adt, cpu_node, "reg", &reg) < 0)
            continue;
        if (ADT_GETPROP_ARRAY(adt, cpu_node, "cpu-impl-reg", cpu_impl_reg) < 0) {
            u32 reg_len;
            const u64 *regs = adt_getprop(adt, arm_io_node, "reg", &reg_len);
            if (!regs)
                continue;
            u32 index = 2 * i + 2;
            if (reg_len < index)
                continue;
            memcpy(cpu_impl_reg, &regs[index], 16);
        }

        cpu_info[i].valid = true;
        cpu_info[i].core = FIELD_GET(CPU_REG_CORE, reg);
        cpu_info[i].cluster = FIELD_GET(CPU_REG_CLUSTER, reg);
        cpu_info[i].die = FIELD_GET(CPU_REG_DIE, reg);
        cpu_info[i].impl_reg = cpu_impl_reg[0];
    }

    cpu_start_base = pmgr_reg + cpu_start_off;
    smp_initialized = true;

    return 0;
}

/* The boot CPU is to come back to this image when it loses its state, where that can be said */
static void smp_set_boot_rvbar(const struct cpu_info *cpu)
{
    // Check if already locked
    if (FIELD_GET(RVBAR_LOCK, read64(cpu->impl_reg)))
        return;

    // Unlocked, write _vectors_start into boot CPU's rvbar
    write64(cpu->impl_reg, (u64)_vectors_start);
    sysop("dmb sy");
}

void smp_start_secondaries(void)
{
    printf("Starting secondary CPUs...\n");

    if (!smp_initialized)
        return;

    for (int i = 0; i < smp_max_cpus; i++) {
        struct cpu_info *cpu = &cpu_info[i];

        if (!cpu->valid)
            continue;

        if (i == boot_cpu_idx) {
            smp_set_boot_rvbar(cpu);
            continue;
        }

        smp_start_cpu(i, cpu);
    }
}

/*
 * Start a single CPU, if it does not run m1n1 yet. Returns NULL if it does then, and why not
 * otherwise. Unlike smp_start_secondaries() this refuses when the core would not come up in
 * this image, which is the case after chainloading an image with a different layout on a
 * machine whose RVBARs are locked.
 */
const char *smp_try_start(int cpu)
{
    if (!smp_initialized || !smp_has_cpu(cpu))
        return "there is no such CPU";
    if (!cpu_info[cpu].valid)
        return "the device tree does not say how to start it";
    if (cpu == boot_cpu_idx) {
        smp_set_boot_rvbar(&cpu_info[cpu]);
        return NULL;
    }
    if (smp_is_alive(cpu))
        return NULL;

    u64 rvbar = read64(cpu_info[cpu].impl_reg);

    if (!cpu_features->apple_sysregs_unlocked && (rvbar & RVBAR_ADDR) != (u64)_vectors_start) {
        printf("Not starting CPU %d: RVBAR (=0x%lx) is locked and differs from entry point "
               "(=0x%lx)\n",
               cpu, rvbar & RVBAR_ADDR, (u64)_vectors_start);
        return "its reset vector is locked to another image of m1n1";
    }

    smp_start_cpu(cpu, &cpu_info[cpu]);

    return smp_is_alive(cpu) ? NULL : "it did not come up after it was started";
}

bool smp_start_secondary(int cpu)
{
    const char *why = cpu == boot_cpu_idx ? "it is the boot CPU" : smp_try_start(cpu);

    if (why)
        printf("CPU %d cannot be started: %s\n", cpu, why);
    return !why;
}

void smp_stop_secondaries(bool deep_sleep)
{
    printf("Stopping secondary CPUs...\n");

    if (!smp_initialized)
        return;

    smp_set_wfe_mode(true);

    for (int i = 0; i < smp_max_cpus; i++) {
        struct cpu_info *cpu = &cpu_info[i];

        if (!cpu->valid || i == boot_cpu_idx)
            continue;

        smp_stop_cpu(i, cpu, deep_sleep);
    }
}

void smp_send_ipi(int cpu)
{
    if (cpu >= smp_max_cpus)
        return;

    u64 mpidr = spin_table[cpu].mpidr;
    if (cpu_features->fast_ipi) {
        msr(SYS_IMP_APL_IPI_RR_GLOBAL_EL1, (mpidr & 0xff) | ((mpidr & 0xff00) << 8));
    } else {
        aic_write(AIC_IPI_SEND, AIC_IPI_SEND_CPU(cpu));
    }
}

/*
 * Have the CPU run func with these arguments, and wait until it has taken the call. Returns
 * false, and leaves its spin table as it is, if the CPU is not there to take it or has a call
 * it is not done with, such as the hypervisor's that has it run the guest until it leaves.
 */
bool smp_call4(int cpu, void *func, u64 arg0, u64 arg1, u64 arg2, u64 arg3)
{
    return smp_call4_until(cpu, func, arg0, arg1, arg2, arg3, SMP_NO_DEADLINE);
}

/*
 * As smp_call4(), but waits for the CPU to take the call only until the system counter is past
 * deadline (timeout_calculate()). Returns false as well if it has not taken it by then; the
 * call stays where the CPU finds it.
 */
bool smp_call4_until(int cpu, void *func, u64 arg0, u64 arg1, u64 arg2, u64 arg3, u64 deadline)
{
    if (cpu >= smp_max_cpus)
        return false;

    struct spin_table *target = &spin_table[cpu];

    /* Unless it is in smp_boot_cpu_wait() */
    if (cpu == boot_cpu_idx && !target->flag)
        return false;

    sysop("dmb sy");
    if (target->target)
        return false;

    u64 flag = target->flag;
    target->args[0] = arg0;
    target->args[1] = arg1;
    target->args[2] = arg2;
    target->args[3] = arg3;
    sysop("dmb sy");
    target->target = (u64)func;
    sysop("dsb sy");

    if (wfe_mode)
        sysop("sev");
    else
        smp_send_ipi(cpu);

    while (target->flag == flag) {
        if (timeout_expired(deadline))
            return false;
        sysop("dmb sy");
    }
    return true;
}

u64 smp_wait(int cpu)
{
    if (cpu >= smp_max_cpus)
        return 0;

    smp_wait_until(cpu, SMP_NO_DEADLINE);
    return spin_table[cpu].retval;
}

/* As smp_wait(), until deadline. Returns false if the CPU is not done with the call by then. */
bool smp_wait_until(int cpu, u64 deadline)
{
    struct spin_table *target = &spin_table[cpu];

    while (target->target) {
        if (timeout_expired(deadline))
            return false;
        sysop("dmb sy");
    }
    return true;
}

void smp_set_wfe_mode(bool new_mode)
{
    wfe_mode = new_mode;
    sysop("dsb sy");

    for (int cpu = 0; cpu < smp_max_cpus; cpu++)
        if (cpu != boot_cpu_idx && smp_is_alive(cpu))
            smp_send_ipi(cpu);

    sysop("sev");
}

bool smp_is_alive(int cpu)
{
    if (cpu >= smp_max_cpus)
        return false;

    return spin_table[cpu].flag;
}

/* Whether a secondary CPU that runs m1n1 waits for something to do */
bool smp_is_idle(int cpu)
{
    if (!smp_is_alive(cpu))
        return false;

    sysop("dmb sy");
    return !spin_table[cpu].target;
}

/*
 * For the log: the count in the CPU's spin table, 1 once it runs m1n1 and one more for each call
 * it has taken (0: not running m1n1, or the boot CPU not in smp_boot_cpu_wait()), and the
 * function it has been called to run and is not done with (0: none).
 */
u64 smp_call_count(int cpu)
{
    return spin_table[cpu].flag;
}

u64 smp_current_call(int cpu)
{
    return spin_table[cpu].target;
}

/* Whether the device tree has this CPU, running or not */
bool smp_has_cpu(int cpu)
{
    return cpu >= 0 && cpu < smp_max_cpus && cpu_nodes[cpu];
}

uint64_t smp_get_mpidr(int cpu)
{
    if (cpu >= smp_max_cpus)
        return 0;

    return spin_table[cpu].mpidr;
}

/* CLIDR_EL1 as the CPU has read it when it came up in m1n1, 0 if it has not */
u64 smp_get_clidr(int cpu)
{
    return spin_table[cpu].clidr;
}

/* The lowest address of the EL2 stack of a secondary CPU, SECONDARY_STACK_SIZE bytes */
u8 *smp_secondary_stack(int cpu)
{
    return secondary_stacks + cpu * SECONDARY_STACK_SIZE;
}

u64 smp_get_release_addr(int cpu)
{
    struct spin_table *target = &spin_table[cpu];

    if (cpu >= smp_max_cpus)
        return 0;

    target->args[0] = 0;
    target->args[1] = 0;
    target->args[2] = 0;
    target->args[3] = 0;
    return (u64)&target->target;
}
