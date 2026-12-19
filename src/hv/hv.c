/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "hv.h"
#include "adt.h"
#include "assert.h"
#include "cpu_regs.h"
#include "display.h"
#include "gxf.h"
#include "heapblock.h"
#include "hv_sprr.h"
#include "malloc.h"
#include "memory.h"
#include "pcie.h"
#include "smp.h"
#include "string.h"
#include "usb.h"
#include "usb_dwc3.h"
#include "utils.h"

#define HV_TICK_RATE      1000
#define HV_SLOW_TICK_RATE 1

/*
 * Where a core starts the guest at PSCI CPU_ON (Arm DEN 0022 F.b 6.4.1, 6.4.3.3): at EL1 with
 * its own stack pointer, and all four exception masks set
 */
#define HV_CPU_ON_SPSR (SPSR_D | SPSR_A | SPSR_I | SPSR_F | SPSR_M_EL1H)

/* How long a core with nothing left to do may take to get back to where it waits */
#define HV_IDLE_TIMEOUT_US 10000
/*
 * How long a core the guest ran on may take to get back to where it waits, once the guest is
 * left and the boot core has waited a while already (hv_start()). One that takes longer is
 * named and not waited for, so that what was counted still gets printed.
 */
#define HV_EXIT_TIMEOUT_US 1000000
/*
 * How long a core has, from PSCI CPU_ON, to get everything it is to have and set off into the
 * guest (hv_start_secondary()). As long as m1n1 gives a core it starts (src/smp.c).
 */
#define HV_CPU_ON_TIMEOUT_US 100000

void hv_enter_guest(u64 x0, u64 x1, u64 x2, u64 x3, void *entry, u64 spsr);
void hv_exit_guest(void) __attribute__((noreturn));

extern char _hv_vectors_start[0];

u64 hv_tick_interval;
u64 hv_secondary_tick_interval;

int hv_pinned_cpu;
int hv_want_cpu;

enum hv_sptm_mode hv_sptm_mode = SPTM_NONE;
bool hv_genter_trap_enabled = false;

static bool hv_has_ecv;
static bool hv_leaving; // every core is to leave the guest, and the hypervisor ends
/* The guest has been entered, and not every core has left it since (hv_start()) */
static bool hv_guest_entered;
/*
 * What the hypervisor keeps for each core: smp_max_cpus slots each, taken from the heap at the
 * first hv_init() and kept from then on (hv_alloc_cpus()).
 */
static bool *hv_should_exit;
bool *hv_started_cpus;
/* A bit for each core that runs the guest now, in words of 64: hv_set_in_guest() */
static u64 *hv_cpus_in_guest;
u64 *hv_saved_sp; // hv_asm.S

/* Why a core of the device tree did not come into EL2 at hv_init(), NULL if it did */
static const char **hv_cpu_missing;

/* What a core is let into the guest with. It reads this once it is on its way there. */
static struct hv_cpu_entry {
    void *entry;
    u64 regs[4];
    u64 count; // how often it was let in since hv_init()
} *hv_cpu_entry;

/* Whether the core runs the guest now: in, on its way in; out, in EL2 */
void hv_set_in_guest(int cpu, bool in)
{
    u64 *word = &hv_cpus_in_guest[cpu / 64];

    if (in)
        __atomic_or_fetch(word, BIT(cpu % 64), __ATOMIC_ACQUIRE);
    else
        __atomic_and_fetch(word, ~BIT(cpu % 64), __ATOMIC_ACQUIRE);
}

static bool hv_any_in_guest(void)
{
    for (int i = 0; i < DIV_ROUND_UP(smp_max_cpus, 64); i++)
        if (__atomic_load_n(&hv_cpus_in_guest[i], __ATOMIC_ACQUIRE))
            return true;
    return false;
}

/* what, then the indices of the cores that run the guest now */
static void hv_print_in_guest(const char *what)
{
    printf("%s", what);
    for (int cpu = 0; cpu < smp_max_cpus; cpu++)
        if (__atomic_load_n(&hv_cpus_in_guest[cpu / 64], __ATOMIC_ACQUIRE) & BIT(cpu % 64))
            printf(" %d", cpu);
    printf("\n");
}

/*
 * How deep each core goes into its EL2 stack, the one the hypervisor runs on for it: the boot
 * core's is m1n1's own, the others' are smp_secondary_stack() (src/smp.c). Each core marks what it
 * has not used of it the first time it enters the guest after hv_init(), and hv_stack_report()
 * finds the deepest word that is not the mark any more (SiliconNT docs/findings/0100).
 */
extern u8 _stack_top[], _stack_bot[];

#define HV_STACK_MARK 0x4b4354534b435453UL // "STCKSTCK"
/* Left as it is below where hv_stack_mark() is: its own frame and what it may call */
#define HV_STACK_SLACK 1024

static bool *hv_stack_marked;

static void hv_stack_range(int cpu, u64 *low, u64 *high)
{
    if (cpu == boot_cpu_idx) {
        /* The lowest page is a guard page: mmu_add_default_mappings() unmaps it (src/memory.c) */
        *low = (u64)_stack_top + get_page_size();
        *high = (u64)_stack_bot;
    } else {
        *low = (u64)smp_secondary_stack(cpu);
        *high = *low + SECONDARY_STACK_SIZE;
    }
}

/* On the core itself, once per hv_init(). Not if it does not run on that stack. */
static void hv_stack_mark(void)
{
    int cpu = smp_id();
    u64 here = (u64)__builtin_frame_address(0);
    u64 low, high;

    if (hv_stack_marked[cpu])
        return;
    hv_stack_range(cpu, &low, &high);
    if (here < low + HV_STACK_SLACK || here > high)
        return;

    for (volatile u64 *p = (u64 *)low; (u64)p < here - HV_STACK_SLACK; p++)
        *p = HV_STACK_MARK;
    hv_stack_marked[cpu] = true;
}

/*
 * For the log, with every core out of the guest. What a core used before it marked its stack,
 * down to HV_STACK_SLACK below where it was then, counts as used.
 */
static void hv_stack_report(void)
{
    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        u64 low, high;
        const u64 *p;

        if (!hv_stack_marked[cpu])
            continue;
        hv_stack_range(cpu, &low, &high);
        for (p = (const u64 *)low; (u64)p < high && *p == HV_STACK_MARK; p++)
            ;
        printf("HV: CPU %d used at most %ld KiB of its %ld KiB EL2 stack\n", cpu,
               (high - (u64)p) >> 10, (high - low) >> 10);
    }
}

/*
 * What the hypervisor has counted since hv_init(), for the log: when the host has stopped the
 * guest (hv_exc.c), and at the end (hv_start()). Called with the hypervisor lock held and every
 * core out of the guest.
 */
void hv_report(void)
{
    hv_vgic_report();
    hv_wfi_report();
    hv_lock_report();
    hv_stack_report();
    hv_psci_report();
    hv_pmu_report();
    hv_dbg_report();
    hv_xtrack_report();
    hv_stat_report();
}

/*
 * Where each core is, for when one has not come where it was waited for: CPU_ON timed out
 * (hv_start_secondary()), the host has stopped the guest (hv_exc.c), or a core did not get back
 * at the end (hv_start()). Called with the hypervisor lock held.
 */
void hv_report_cpus(void)
{
    u64 freq = mrs(CNTFRQ_EL0);
    int owner = hv_lock_owner();

    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        char crumbs[9];
        u64 since = hv_lock_wait_began(cpu);

        if (!smp_has_cpu(cpu))
            continue;

        breadcrumbs_of(cpu, crumbs);
        printf("HV: CPU %d: %s, spin table at %ld, in call 0x%lx, breadcrumbs \"%s\", ", cpu,
               hv_started_cpus[cpu] ? "in the guest" : "not in the guest", smp_call_count(cpu),
               smp_current_call(cpu), crumbs);
        if (since)
            printf("waiting for the lock for %ld us\n", (mrs(CNTPCT_EL0) - since) * 1000000 / freq);
        else
            printf("not waiting for the lock\n");
    }

    if (owner < 0)
        printf("HV: no CPU has the hypervisor lock\n");
    else
        printf("HV: CPU %d has the hypervisor lock\n", owner);
}

static u64 *hv_cpu_state_regs;

static bool hv_cpu_state_access(struct exc_info *ctx, u64 ipa, u64 *val, bool write, int width)
{
    if (width != 2 && width != 3)
        return false;
    if (write)
        return hv_pa_rw(ctx, ipa, val, write, width);

    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        u64 base = hv_cpu_state_regs[cpu];
        if (!base)
            continue;
        if (ipa != base)
            continue;

        /* Clear out the lower byte when the core hasn't been started by the guest yet */
        if (!hv_pa_rw(ctx, ipa, val, write, width))
            return false;
        if (!hv_started_cpus[cpu])
            *val &= ~0xffUL;
        return true;
    }

    return false;
}

/*
 * For macOS under SPTM only, which upstream added this for: it reads the register of each core
 * at cpu-impl-reg + 0x100 over and over. Any other guest reads it as the hardware has it, like
 * every other register of the cores (SiliconNT docs/design/core.md, 1).
 */
static bool hv_cpu_state_setup_hook(void)
{
    int node;

    memset(hv_cpu_state_regs, 0, smp_max_cpus * sizeof(*hv_cpu_state_regs));

    if (hv_sptm_mode == SPTM_NONE)
        return true;

    node = adt_path_offset(adt, "/cpus");
    if (node < 0)
        return false;

    ADT_FOREACH_CHILD(adt, node)
    {
        u32 cpu;
        u64 reg[2];

        if (ADT_GETPROP(adt, node, "cpu-id", &cpu) != sizeof(cpu))
            return false;
        if (ADT_GETPROP_ARRAY(adt, node, "cpu-impl-reg", reg) != sizeof(reg))
            return false;

        hv_cpu_state_regs[cpu] = reg[0] + 0x100;
        if (hv_map_hook(hv_cpu_state_regs[cpu], hv_cpu_state_access, 8) < 0)
            return false;
    }

    sysop("dsb ishst");
    sysop("tlbi vmalls12e1is");
    sysop("dsb ish");
    sysop("isb");
    return true;
}

struct hv_secondary_info_t {
    uint64_t hcr;
    uint64_t hacr;
    uint64_t vtcr, vttbr;
    uint64_t mdcr;
    uint64_t mdscr;
    uint64_t amx_ctl;
    uint64_t apvmkeylo, apvmkeyhi, apsts;
    uint64_t actlr_el2;
    uint64_t actlr_el1;
    uint64_t cnthctl;
    uint64_t sprr_config;
    uint64_t gxf_config;
    uint64_t agt_cnt_rdir_el1;
    uint64_t agt_cnt_rdir_el12;
};

static struct hv_secondary_info_t hv_secondary_info;

/* For SPTM_NESTED_VIRT only: a page for each core, from hv_init() on */
static u64 (*nvMem)[0x800];
static u64 (*anvMem)[0x800];

static void hv_enable_sme_zt0(void)
{
    u64 sme = FIELD_GET(ID_AA64PFR1_SME, mrs(SYS_ID_AA64PFR1_EL1));
    if (sme != ID_AA64PFR1_SME2)
        return;

    /* Don't trap SME instructions to EL2 */
    reg_set(SYS_SMCR_EL2, SMCR_EZT0);
}

/* must be called before hv_init */
void hv_sptm_set_mode(enum hv_sptm_mode mode)
{
    /*
     * hv_sprr.c write-protects the 16 KB pages of its guest one stage 2 page at a time, and
     * stage 2 has 4 KB pages in this tree (hv_vm.c): three quarters would stay writable.
     */
    if (mode == SPTM_EMULATION)
        panic("HV: SPTM emulation needs 16 KB pages in stage 2, this tree has 4 KB\n");

    printf("HV: SPTM mode %d\n", mode);
    hv_sptm_mode = mode;
}

/*
 * Whether a core that runs m1n1 waits for something to do, or does so within timeout_us. One
 * that has just left the guest may not be back where it waits yet (hv_enter_secondary()); one
 * that m1n1 uses for something else, as hv_wdt.c does, will not be.
 */
static bool hv_cpu_waits(int cpu, int timeout_us)
{
    for (int us = 0; us < timeout_us; us++) {
        if (smp_is_idle(cpu))
            return true;
        udelay(1);
    }
    return false;
}

/*
 * Have every core of the device tree run m1n1, where it waits in EL2 for the guest's CPU_ON
 * (hv_psci.c). What did not work is kept for hv_start(), and said here as well: this is where
 * the screen is still m1n1's.
 */
static void hv_start_cpus(void)
{
    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        u64 line;

        hv_cpu_missing[cpu] = NULL;
        hv_cpu_entry[cpu].count = 0;
        if (!smp_has_cpu(cpu))
            continue;

        hv_cpu_missing[cpu] = smp_try_start(cpu);
        if (!hv_cpu_missing[cpu] && cpu != boot_cpu_idx && !hv_cpu_waits(cpu, HV_IDLE_TIMEOUT_US))
            hv_cpu_missing[cpu] = "it is busy with something else of m1n1";
        if (hv_cpu_missing[cpu])
            continue;

        if (cpu == boot_cpu_idx) {
            line = hv_xtrack_line();
        } else {
            bool taken = smp_call0(cpu, hv_xtrack_line);
            assert(taken);
            line = smp_wait(cpu);
        }
        if (line < HV_XTRACK_LINE) {
            printf("HV: CPU %d: the smallest data cache line is %ld bytes, and cache maintenance "
                   "here goes by %ld\n",
                   cpu, line, HV_XTRACK_LINE);
            hv_cpu_missing[cpu] = "its data cache lines are too small";
        }
    }

    hv_cpus_ready();
}

/* Whether hv_init() has every core of the device tree in EL2. Says which are not, and why. */
bool hv_cpus_ready(void)
{
    bool ready = true;

    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        if (!hv_cpu_missing[cpu])
            continue;
        printf("HV: CPU %d is not in EL2: %s\n", cpu, hv_cpu_missing[cpu]);
        ready = false;
    }

    return ready;
}

/*
 * Every core of the guest into EL2, as _hv_exc_proxy() has them before it tells the host. The
 * hypervisor lock is taken first, unless this core has it or is queued for it already, but not
 * waited for longer than STUCK_US: the core that has it may be what is stuck. It is not let go
 * of again: the cores wait for it in EL2 from then on, and the guest does not run again. False
 * if some core did not come back.
 */
static bool hv_stop_guest_cores(void)
{
    if (!hv_lock_held_or_queued())
        hv_lock_until(timeout_calculate(STUCK_US));
    return hv_rendezvous_try();
}

/*
 * m1n1 has waited too long for what (stuck() of src/utils.c; SiliconNT
 * docs/design/stop-guest.md): every core of the guest is called back to EL2, and the screen shows
 * what was waited for, where each core went last, who has which lock, and how the USB ports m1n1
 * talks over are. If a core does not come back, the screen is still the guest's, and is left to
 * it. The same is sent to the host over USB. Then this core halts, until the owner holds the
 * power button.
 */
static void __attribute__((noreturn)) hv_stuck(const char *what)
{
    bool guest = hv_guest_entered;
    bool usb_used[IODEV_MAX] = {false};

    /* The cores waiting for the lock wait on: the guest is stopped on purpose */
    hv_lock_hold_long();
    bool all_back = !guest || hv_stop_guest_cores();
    /* From here on not even an SError is taken: m1n1 would restart on one (hv_stop.c) */
    sysop("msr daifset, #0xf");

    /* The virtual UART is on one of these */
    for (iodev_id_t id = IODEV_USB0; id < IODEV_MAX; id++)
        usb_used[id] = iodev_get_usage(id) != 0;
    struct iodev_taken taken = iodev_console_take_over();
    if (all_back)
        hv_take_screen();

    /* At most 77 characters to a line: the console of the M4 has 78 columns */
    printf("m1n1 is stuck waiting for %s\n", what);
    for (int cpu = 0; cpu < smp_max_cpus; cpu++) {
        char crumbs[9];

        if (!smp_has_cpu(cpu))
            continue;
        breadcrumbs_of(cpu, crumbs);
        printf("CPU %d: breadcrumbs \"%s\", spin table at %ld, in call 0x%lx\n", cpu, crumbs,
               smp_call_count(cpu), smp_current_call(cpu));
    }
    printf("console lock: CPU %ld\n", taken.console_owner);
    iodev_print_locks();
    for (iodev_id_t id = IODEV_USB0; id < IODEV_MAX; id++)
        if (usb_used[id])
            usb_dwc3_report(iodev_get_opaque(id));
    if (guest)
        hv_report_cpus();
    if (!all_back)
        hv_print_in_guest("HV: CPUs still in the guest:");

    /*
     * This core handles the events of the USB controllers now, and sends what their rings hold
     * and the scene. Each wait for USB gives up after STUCK_US: stuck() returns false here.
     */
    iodev_usb_take_over(&taken);
    iodev_console_write(NULL, 0);
    iodev_console_flush();

    hv_stop_halt();
}

/*
 * The per-CPU state of the hypervisor, at the first hv_init(). Not again after: a core may still
 * be on its way out of the guest of the last time, and the state stays where it is.
 */
static void hv_alloc_cpus(void)
{
    if (hv_started_cpus)
        return;

    hv_should_exit = calloc(smp_max_cpus, sizeof(*hv_should_exit));
    hv_started_cpus = calloc(smp_max_cpus, sizeof(*hv_started_cpus));
    hv_cpus_in_guest = calloc(DIV_ROUND_UP(smp_max_cpus, 64), sizeof(*hv_cpus_in_guest));
    hv_saved_sp = calloc(smp_max_cpus, sizeof(*hv_saved_sp));
    hv_cpu_missing = calloc(smp_max_cpus, sizeof(*hv_cpu_missing));
    hv_cpu_entry = calloc(smp_max_cpus, sizeof(*hv_cpu_entry));
    hv_stack_marked = calloc(smp_max_cpus, sizeof(*hv_stack_marked));
    hv_cpu_state_regs = calloc(smp_max_cpus, sizeof(*hv_cpu_state_regs));
}

void hv_init(enum hv_host host)
{
    hv_alloc_cpus();
    hv_exc_init();
    hv_stop_init(host);
    stuck_set_handler(hv_stuck);
    pcie_shutdown();
    // Make sure we wake up DCP if we put it to sleep, just quiesce it to match ADT
    if (display_is_external && display_start_dcp() >= 0)
        display_shutdown(DCP_QUIESCED);
    // reenable hpm interrupts for the guest for unused iodevs
    usb_hpm_restore_irqs(0);
    // Before any core waits: M4 loses CPU state in WFI (src/kboot.c)
    smp_set_wfe_mode(true);
    // Before hv_vgic_init(), which gives a Redistributor to every core that runs m1n1
    hv_start_cpus();
    hv_wdt_init();

    hv_pt_init();
    hv_sprr_init();
    hv_aic_init();

    // Configure hypervisor defaults
    hv_write_hcr(HCR_API | // Allow PAuth instructions
                 HCR_APK | // Allow PAuth key registers
                 HCR_TEA | // Trap external aborts
                 HCR_E2H | // VHE mode (forced)
                 HCR_RW |  // AArch64 guest
                 HCR_AMO | // Trap SError exceptions
                 HCR_IMO | // Take IRQs to EL2, the guest gets them as virtual interrupts
                 HCR_TWI | // Trap WFI: the core waits in EL2, see hv_wfi.c
                 HCR_VM);  // Enable stage 2 translation
    sysop("isb");

    hv_vgic_init();

    if (hv_sptm_mode == SPTM_EMULATION) {
        hv_write_hcr(mrs(HCR_EL2) | HCR_EnSCXT);
        if (FIELD_GET(ID_AA64PFR1_MTE, mrs(SYS_ID_AA64PFR1_EL1)) >= ID_AA64PFR1_MTE2) {
            hv_write_hcr(mrs(HCR_EL2) | HCR_ATA);
            sysop("isb");
        }
    }

    if (hv_sptm_mode == SPTM_NESTED_VIRT) {
        printf("Enabling NV\n");
        if (!nvMem) {
            nvMem = memalign(0x4000, smp_max_cpus * sizeof(*nvMem));
            anvMem = memalign(0x4000, smp_max_cpus * sizeof(*anvMem));
            memset(nvMem, 0, smp_max_cpus * sizeof(*nvMem));
            memset(anvMem, 0, smp_max_cpus * sizeof(*anvMem));
        }
        hv_write_hcr(mrs(SYS_HCR_EL2) | HCR_NV2 | HCR_NV);
        msr(VNCR_EL2, &nvMem[0]);
        msr(SYS_IMP_APL_AVNCR_EL2, &anvMem[0]);
    }

    // No guest vectors initially
    msr(VBAR_EL12, 0);

    // Compute tick interval
    hv_tick_interval = mrs(CNTFRQ_EL0) / HV_TICK_RATE;

    hv_has_ecv = mrs(ID_AA64MMFR0_EL1) & (0xfULL << 60);

    if (hv_has_ecv) {
        printf("HV: ECV enabled\n");
        reg_set(CNTHCTL_EL2,
                CNTHCTL_EL1NVVCT | CNTHCTL_EL1NVPCT | CNTHCTL_EL1TVT | CNTHCTL_EL1PCTEN);
        hv_secondary_tick_interval = mrs(CNTFRQ_EL0) / HV_SLOW_TICK_RATE;
    } else {
        printf("HV: No ECV supported\n");
        // Enable physical timer for EL1
        msr(CNTHCTL_EL2, CNTHCTL_EL1PTEN | CNTHCTL_EL1PCTEN);

        hv_secondary_tick_interval = hv_tick_interval;
    }

    hv_lock_init();
    hv_stat_init();
    memset(hv_stack_marked, 0, smp_max_cpus * sizeof(*hv_stack_marked));
    // After CNTHCTL_EL2 has been set up above: this adds the event stream
    hv_wfi_init();
    hv_psci_init();
    hv_pmu_init();
    hv_dbg_init();
    hv_xtrack_init();

    // Set deep WFI back to defaults
    if (cpu_features->apple_sysregs_unlocked)
        reg_mask(SYS_IMP_APL_CYC_OVRD, CYC_OVRD_WFI_MODE_MASK, CYC_OVRD_WFI_MODE(0));

    hv_enable_sme_zt0();

    sysop("dsb ishst");
    sysop("tlbi alle1is");
    sysop("dsb ish");
    sysop("isb");
}

static void hv_set_gxf_vbar(void)
{
    msr(SYS_IMP_APL_VBAR_GL1, _hv_vectors_start);
}

/*
 * The core that does what one of them has to do for all: the tick (hv_exc_fiq()), and the SPIs
 * that go to any core (hv_vgic.c). The boot core; while the guest has that turned off, the one
 * with the lowest index that the guest runs on. -1 if it runs on none.
 */
int hv_lead_cpu(void)
{
    if (boot_cpu_idx >= 0 && __atomic_load_n(&hv_started_cpus[boot_cpu_idx], __ATOMIC_SEQ_CST))
        return boot_cpu_idx;
    for (int i = 0; i < smp_max_cpus; i++)
        if (__atomic_load_n(&hv_started_cpus[i], __ATOMIC_SEQ_CST))
            return i;
    return -1;
}

/* Whether the guest is being left. Nothing but that is to happen with it then. */
bool hv_is_leaving(void)
{
    return __atomic_load_n(&hv_leaving, __ATOMIC_SEQ_CST);
}

/*
 * The guest is left: every core is to leave it, and then the hypervisor ends on the boot core, in
 * hv_start(). Called with the hypervisor lock held, on whichever core it is that has been told.
 */
static void hv_leave(void)
{
    __atomic_store_n(&hv_leaving, true, __ATOMIC_SEQ_CST);

    /* Those in the guest, and those that wait in EL2 for a WFI of the guest to end (hv_wfi.c) */
    sysop("dsb ishst");
    for (int i = 0; i < smp_max_cpus; i++)
        if (i != smp_id() && hv_started_cpus[i])
            smp_send_ipi(i);
    /* The boot core, should the guest have turned it off */
    sysop("sev");
}

/*
 * This core leaves the guest and goes back to where it was let in from, hv_start() or
 * hv_enter_secondary(): it has been told to, or the guest has turned it off. Called with the
 * hypervisor lock held, which is let go of. From then on it is not one of the cores the guest
 * runs on, and can become one again.
 */
void hv_leave_guest(void)
{
    int cpu = smp_id();
    u64 count = hv_cpu_entry[cpu].count;

    __atomic_store_n(&hv_started_cpus[cpu], false, __ATOMIC_SEQ_CST);

    /* A core the host wanted to see is not going to get there: nobody is to wait for it */
    if (hv_want_cpu == cpu)
        hv_want_cpu = -1;
    if (hv_pinned_cpu == cpu)
        hv_pinned_cpu = -1;

    /* Neither the tick nor the timers of the guest are for a core that waits */
    msr(CNTP_CTL_EL0, 0);
    msr(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2, 0);
    sysop("isb");

    /* The last one: there is nobody left to turn another one on */
    if (hv_lead_cpu() < 0)
        hv_leave();
    if (!hv_leaving)
        hv_vgic_cpu_off();

    /* As for the way in, hv_start_secondary(): the guest may do this over and over */
    if (hv_leaving || !(count & (count - 1)))
        printf("HV: Exiting from CPU %d\n", cpu);

    hv_unlock();
    hv_exit_guest();
}

/*
 * What has made the boot core leave the guest may be PSCI CPU_OFF (hv_cpu_off()): until the guest
 * is left, it waits for CPU_ON then, as the other cores do in smp_secondary_entry(), and this is
 * called every time before it sleeps.
 */
static bool hv_boot_cpu_waits(void)
{
    if (hv_is_leaving())
        return false;

    /*
     * AIC tells the boot core of its lines, in the guest or not (R50: SiliconNT
     * docs/findings/0098), so it goes on taking them for the guest. An IRQ is masked here; the
     * event stream (hv_wfi.c) is what ends the WFE. There is no maintenance interrupt among them:
     * the list registers are empty (hv_vgic_cpu_off()).
     *
     * It does not wait for the lock: who has it may be waiting for this core, to let it into the
     * guest. There may be another line as well. So it does not sleep before it has looked again.
     */
    if (mrs(ISR_EL1) & ISR_I) {
        if (hv_try_lock()) {
            /* Who had the lock may have masked the line since */
            if ((mrs(ISR_EL1) & ISR_I) && !hv_vgic_handle_irq())
                hv_panic("HV: CPU %d: an IRQ that is nobody's, the guest has it turned off\n",
                         smp_id());
            hv_unlock();
        }
        sysop("sevl");
    }

    return true;
}

/*
 * Runs the guest until it is left. Returns whether every core has left it by then: true too
 * when it was not entered.
 */
bool hv_start(void *entry, u64 regs[4])
{
    if (boot_cpu_idx == -1) {
        printf("Boot CPU has not been found, can't start hypervisor\n");
        return true;
    }

    if (!hv_cpus_ready()) {
        printf("HV: the guest would not have all its CPUs; can't start the hypervisor\n");
        return true;
    }

    if (!hv_vgic_ranges_free()) {
        printf("HV: the guest would not find its GIC; can't start the hypervisor\n");
        return true;
    }

    /* hv_init() has said why: no table of AIC lines and SPIs, or the GIC could not be mapped */
    if (!hv_vgic_ready()) {
        printf("HV: the guest would have no GIC; can't start the hypervisor\n");
        return true;
    }

    if (!hv_cpu_power_init()) {
        printf("HV: CPU power protection hooks failed; can't start the hypervisor\n");
        return true;
    }

    if (!hv_amcc_init()) {
        printf("HV: AMCC interrupt hook failed; can't start the hypervisor\n");
        return true;
    }

    if (!hv_cpu_state_setup_hook()) {
        printf("CPU state hook setup failed, can't start the hypervisor\n");
        return true;
    }

    /* Both loaders have made every mapping by now: one check for the two */
    if (hv_pt_check_ctrr() < 0) {
        printf("HV: the guest has memory the other cores cannot write; can't start the "
               "hypervisor\n");
        return true;
    }

    /*
     * What the tables, the shadow pages and the rest of m1n1 have left of what was kept for
     * them (selfboot_m1n1_heap()). dlmalloc may have more, of what it has taken already.
     */
    size_t heap_left;
    if (heapblock_left(&heap_left))
        printf("HV: %zu KiB of m1n1's heap left below its limit\n", heap_left >> 10);
    else
        printf("HV: m1n1's heap has no limit\n");

    memset(hv_should_exit, 0, smp_max_cpus * sizeof(*hv_should_exit));
    memset(hv_started_cpus, 0, smp_max_cpus * sizeof(*hv_started_cpus));

    hv_leaving = false;
    hv_started_cpus[boot_cpu_idx] = true;

    msr(VMPIDR_EL2, mrs(MPIDR_EL1));
    msr(VBAR_EL1, _hv_vectors_start);

    if (gxf_enabled())
        gl2_call(hv_set_gxf_vbar, 0, 0, 0, 0);

    hv_secondary_info.hcr = mrs(HCR_EL2);
    hv_secondary_info.hacr = mrs(HACR_EL2);
    hv_secondary_info.vtcr = mrs(VTCR_EL2);
    hv_secondary_info.vttbr = mrs(VTTBR_EL2);
    hv_secondary_info.mdcr = mrs(MDCR_EL2);
    hv_secondary_info.mdscr = mrs(MDSCR_EL1);
    hv_secondary_info.amx_ctl = mrs(SYS_IMP_APL_AMX_CTL_EL2);
    hv_secondary_info.apvmkeylo = mrs(SYS_IMP_APL_APVMKEYLO_EL2);
    hv_secondary_info.apvmkeyhi = mrs(SYS_IMP_APL_APVMKEYHI_EL2);
    hv_secondary_info.apsts = mrs(SYS_IMP_APL_APSTS_EL12);
    hv_secondary_info.actlr_el2 = mrs(ACTLR_EL2);
    if (cpu_features->actlr_el2)
        hv_secondary_info.actlr_el1 = mrs(SYS_ACTLR_EL12);
    else
        hv_secondary_info.actlr_el1 = mrs(SYS_IMP_APL_ACTLR_EL12);
    hv_secondary_info.cnthctl = mrs(CNTHCTL_EL2);
    hv_secondary_info.sprr_config = mrs(SYS_IMP_APL_SPRR_CONFIG_EL1);
    hv_secondary_info.gxf_config = mrs(SYS_IMP_APL_GXF_CONFIG_EL1);
    if (cpu_features->counter_redirect) {
        hv_secondary_info.agt_cnt_rdir_el1 = mrs(SYS_IMP_APL_AGTCNTRDIR_EL1);
        hv_secondary_info.agt_cnt_rdir_el12 = mrs(SYS_IMP_APL_AGTCNTRDIR_EL12);
    }

    hv_arm_tick(false);
    hv_pinned_cpu = -1;
    hv_want_cpu = -1;
    memset(hv_cpus_in_guest, 0, DIV_ROUND_UP(smp_max_cpus, 64) * sizeof(*hv_cpus_in_guest));
    hv_set_in_guest(smp_id(), true);
    hv_guest_entered = true;

    hv_write_cntvoff();
    hv_vgic_start();
    hv_stack_mark();
    hv_enter_guest(regs[0], regs[1], regs[2], regs[3], entry, mrs(DAIF) | SPSR_M_EL1H);
    /* Out of the guest through hv_exit_guest(), from a trap that hv_stat.c saw begin */
    hv_stat_class(HV_STAT_NONE);

    /*
     * The guest has turned this core off, or it is all over. In the first case this goes on when
     * it is all over: the guest may have had the core back in the meantime.
     */
    smp_boot_cpu_wait(hv_boot_cpu_waits);

    hv_lock();

    hv_wdt_stop();

    printf("HV: Exiting hypervisor (main CPU)\n");

    hv_unlock();
    // Wait a bit for the guest CPUs to exit on their own if they are in the process.
    udelay(200000);
    hv_lock();

    bool all_back = true;

    for (int i = 0; i < smp_max_cpus; i++) {
        /* One that is not in the guest any more may not be back where it waits yet */
        if (i == boot_cpu_idx || !hv_cpu_entry[i].count)
            continue;
        hv_unlock();
        bool back = hv_cpu_waits(i, HV_EXIT_TIMEOUT_US);
        hv_lock();
        if (!back) {
            printf("HV: CPU %d did not exit\n", i);
            all_back = false;
        }
    }

    if (all_back) {
        printf("HV: All CPUs exited\n");
        hv_guest_entered = false;
    } else {
        hv_report_cpus();
    }
    hv_report();
    hv_vgic_stop();
    hv_unlock();
    return all_back;
}

/*
 * On a core that is about to be let into the guest, every time: the EL2 settings of the boot
 * core, and for EL1 what a core that PSCI has just turned on has, whatever is left there from
 * m1n1 or from the last time the guest ran on it.
 */
static void hv_init_secondary(struct hv_secondary_info_t *info)
{
    int cpu = smp_id();

    /* Which step it got to, should it not get through in time (hv_report_cpus()) */
    hv_wdt_breadcrumb('b');

    if (cpu_features->apple_sysregs_unlocked)
        gxf_init();
    hv_wdt_breadcrumb('g');

    msr(VMPIDR_EL2, mrs(MPIDR_EL1));
    msr(VBAR_EL1, _hv_vectors_start);

    msr(HCR_EL2, info->hcr);
    msr(HACR_EL2, info->hacr);
    msr(VTCR_EL2, info->vtcr);
    msr(VTTBR_EL2, info->vttbr);
    msr(MDCR_EL2, info->mdcr);
    msr(MDSCR_EL1, info->mdscr);

    hv_vgic_init_cpu();
    hv_wdt_breadcrumb('v');

    if (cpu_features->apple_sysregs_unlocked) {
        msr(SYS_IMP_APL_AMX_CTL_EL2, info->amx_ctl);
        msr(SYS_IMP_APL_APVMKEYLO_EL2, info->apvmkeylo);
        msr(SYS_IMP_APL_APVMKEYHI_EL2, info->apvmkeyhi);
        msr(SYS_IMP_APL_APSTS_EL12, info->apsts);
    }
    msr(ACTLR_EL2, info->actlr_el2);
    if (cpu_features->actlr_el2)
        msr(SYS_ACTLR_EL12, info->actlr_el1);
    else
        msr(SYS_IMP_APL_ACTLR_EL12, info->actlr_el1);
    if (cpu_features->apple_sysregs_unlocked) {
        msr(SYS_IMP_APL_SPRR_CONFIG_EL1, info->sprr_config);
        /* GXF_CONFIG is UNDEF unless SPRR is enabled */
        if (info->sprr_config & SPRR_CONFIG_EN)
            msr(SYS_IMP_APL_GXF_CONFIG_EL1, info->gxf_config);
    }
    if (cpu_features->counter_redirect) {
        msr(SYS_IMP_APL_AGTCNTRDIR_EL1, info->agt_cnt_rdir_el1);
        msr(SYS_IMP_APL_AGTCNTRDIR_EL12, info->agt_cnt_rdir_el12);
    }

    if (hv_sptm_mode == SPTM_NESTED_VIRT) {
        msr(VNCR_EL2, &nvMem[smp_id()]);
        msr(SYS_IMP_APL_AVNCR_EL2, &anvMem[smp_id()]);
    }

    if (cpu_features->apple_sysregs_unlocked)
        reg_mask(SYS_IMP_APL_CYC_OVRD, CYC_OVRD_WFI_MODE_MASK, CYC_OVRD_WFI_MODE(0));

    hv_enable_sme_zt0();

    /* Little endian, stage 1 MMU and caches off (Arm DEN 0022 F.b 6.4.3.2, 6.4.3.4) */
    msr(SYS_SCTLR_EL12, mrs(SYS_SCTLR_EL12) & ~(SCTLR_M | SCTLR_C | SCTLR_I | SCTLR_EE));
    /* As on the boot core: no guest vectors. What was there may be m1n1's (src/exception.c). */
    msr(VBAR_EL12, 0);

    hv_exc_init_cpu(cpu);
    hv_wdt_breadcrumb('c');
    hv_xtrack_init_cpu(cpu);
    hv_dbg_init_cpu(cpu);
    hv_pmu_init_cpu(cpu);
    hv_write_cntvoff();
    hv_wdt_breadcrumb('d');

    // For M3 and up, CNTHCTL_EL2 must be written after the counter redirection
    sysop("isb");
    msr(CNTHCTL_EL2, info->cnthctl);

    if (gxf_enabled())
        gl2_call(hv_set_gxf_vbar, 0, 0, 0, 0);
    hv_wdt_breadcrumb('k');
}

static void hv_enter_secondary(void)
{
    const struct hv_cpu_entry *e = &hv_cpu_entry[smp_id()];

    hv_arm_tick(smp_id() != hv_lead_cpu());
    hv_stack_mark();
    /*
     * What waits for this core already: it would otherwise only get it the next time it is in
     * EL2. No lock: hv_vgic_deliver() changes only this core's own state, and what it shares
     * with the others only atomically.
     */
    hv_vgic_deliver();
    hv_enter_guest(e->regs[0], e->regs[1], e->regs[2], e->regs[3], e->entry, HV_CPU_ON_SPSR);
    hv_stat_class(HV_STAT_NONE);
}

/* A core has not got through a step of hv_start_secondary() in time: which, and where all are */
static void hv_print_cpu_on_timeout(int cpu, const char *step)
{
    printf("HV: CPU %d timed out: it did not %s within %d us\n", cpu, step, HV_CPU_ON_TIMEOUT_US);
    hv_report_cpus();
}

/*
 * Let a core that waits in EL2 into the guest, for PSCI CPU_ON and for the host. Called with
 * the hypervisor lock held; the core has everything it is to have when this returns, and is on
 * its way into the guest. Returns false if that core cannot be let in, or did not get that far
 * within HV_CPU_ON_TIMEOUT_US.
 */
bool hv_start_secondary(int cpu, void *entry, u64 regs[4])
{
    u64 deadline = timeout_calculate(HV_CPU_ON_TIMEOUT_US);
    struct hv_cpu_entry *e;

    /* The guest is being left. This core leaves too, on its way back. */
    if (hv_leaving)
        return true;

    if (hv_started_cpus[cpu]) {
        printf("HV: CPU %d is in the guest already\n", cpu);
        return false;
    }

    /* The boot core gets to where it waits once the guest has turned it off (hv_start()) */
    if (cpu != boot_cpu_idx && !smp_is_alive(cpu)) {
        printf("HV: CPU %d is not waiting in m1n1, cannot enter the guest on it\n", cpu);
        return false;
    }

    if (!hv_cpu_waits(cpu, HV_IDLE_TIMEOUT_US)) {
        printf("HV: CPU %d is busy with something else of m1n1\n", cpu);
        return false;
    }

    e = &hv_cpu_entry[cpu];
    e->entry = entry;
    memcpy(e->regs, regs, sizeof(e->regs));
    e->count++;
    /* The first few times: printing takes long, and the caller has the hypervisor lock */
    if (!(e->count & (e->count - 1)))
        printf("HV: CPU %d (MPIDR 0x%lx) enters the guest at %p, x0 = 0x%lx (#%ld)\n", cpu,
               smp_get_mpidr(cpu), entry, regs[0], e->count);

    if (hv_sptm_mode == SPTM_EMULATION)
        hv_sprr_init_secondary(cpu);

    if (!mmu_init_secondary(cpu, deadline)) {
        hv_print_cpu_on_timeout(cpu, "turn on its MMU");
        return false;
    }
    if (!smp_call4_until(cpu, hv_init_secondary, (u64)&hv_secondary_info, 0, 0, 0, deadline) ||
        !smp_wait_until(cpu, deadline)) {
        hv_print_cpu_on_timeout(cpu, "take on the EL2 settings");
        return false;
    }

    hv_should_exit[cpu] = false;
    __atomic_store_n(&hv_started_cpus[cpu], true, __ATOMIC_SEQ_CST);
    hv_set_in_guest(cpu, true);

    if (!smp_call4_until(cpu, hv_enter_secondary, 0, 0, 0, 0, deadline)) {
        /* Taken back: the guest is not to count on it */
        __atomic_store_n(&hv_started_cpus[cpu], false, __ATOMIC_SEQ_CST);
        hv_set_in_guest(cpu, false);
        hv_print_cpu_on_timeout(cpu, "set off into the guest");
        return false;
    }
    return true;
}

/* How often this core has been let into the guest since hv_init() (P_HV_CPU_ENTRY_COUNT) */
u64 hv_cpu_entry_count(int cpu)
{
    return hv_cpu_entry[cpu].count;
}

/* Whether the guest runs on a core other than this one */
static bool hv_others_started(void)
{
    for (int i = 0; i < smp_max_cpus; i++)
        if (i != smp_id() && hv_started_cpus[i])
            return true;
    return false;
}

/*
 * The guest turns this core off: it leaves the guest, with the lock held, and waits in EL2 until
 * hv_start_secondary() lets it in again. Returns only on the last core the guest runs on, which
 * stays in it.
 */
void hv_cpu_off(struct exc_info *ctx)
{
    /* The host is switching to this core: it gets to see it, in this call, before it is gone */
    hv_maybe_switch_cpu(ctx, START_HV, HV_CPU_SWITCH, NULL);

    if (!hv_leaving && !hv_others_started())
        return;

    hv_leave_guest();
}

/*
 * Cores first to first + 63, a bit for each that the guest runs on now, 0 for those beyond the
 * last: the host asks, it is not told (P_HV_STARTED_CPUS)
 */
u64 hv_get_started_cpus(int first)
{
    u64 mask = 0;

    for (int i = first; i < first + 64 && i < smp_max_cpus; i++)
        if (hv_started_cpus[i])
            mask |= BIT(i - first);
    return mask;
}

void hv_exit_cpu(int cpu)
{
    if (cpu == -1)
        cpu = smp_id();

    printf("HV: Requesting exit of CPU#%d from the guest\n", cpu);
    /* The hypervisor ends with the boot core, in the guest or not */
    if (cpu == boot_cpu_idx)
        hv_leave();
    else
        hv_should_exit[cpu] = true;
}

/* The host leaves the guest. Called with the hypervisor lock held, on the core it has stopped. */
void hv_exit_all(void)
{
    hv_leave();
    hv_leave_guest();
}

/* Every core out of the guest into EL2. False if some are still in it after a while. */
bool hv_rendezvous_try(void)
{
    int timeout = 1000000;

    if (!hv_any_in_guest())
        return true;

    /* IPI all CPUs. This might result in spurious IPIs to the guest... */
    for (int i = 0; i < smp_max_cpus; i++) {
        if (i != smp_id() && hv_started_cpus[i]) {
            smp_send_ipi(i);
        }
    }

    while (timeout--) {
        if (!hv_any_in_guest())
            return true;
    }
    return false;
}

void hv_rendezvous(void)
{
    if (!hv_rendezvous_try()) {
        hv_print_in_guest("HV: Failed to rendezvous, missing CPUs:");
        hv_panic("HV: Failed to rendezvous (current: %d)\n", smp_id());
    }
}

bool hv_switch_cpu(int cpu)
{
    if (cpu >= smp_max_cpus || cpu < 0 || !hv_started_cpus[cpu]) {
        printf("HV: CPU #%d is inactive or invalid\n", cpu);
        return false;
    }
    printf("HV: switching to CPU #%d\n", cpu);
    hv_want_cpu = cpu;
    /*
     * hv_rendezvous() only sends IPIs while some core is in the guest. A core that waits out a
     * WFI of its guest in EL2 (hv_wfi.c) is not, and would only look at hv_want_cpu at its
     * next tick.
     */
    if (cpu != smp_id()) {
        sysop("dsb ishst");
        smp_send_ipi(cpu);
    }
    hv_rendezvous();
    return true;
}

/*
 * Only this core is to run the guest, for the host to step it (P_HV_PIN_CPU), or all of them
 * again with -1. Returns false, and changes nothing, for a core the guest does not run on: the
 * others would wait for it for good.
 */
bool hv_pin_cpu(int cpu)
{
    if (cpu != -1 && (cpu < 0 || cpu >= smp_max_cpus || !hv_started_cpus[cpu]))
        return false;

    hv_pinned_cpu = cpu;
    return true;
}

void hv_write_hcr(u64 val)
{
    if (gxf_enabled() && !in_gl12())
        gl2_call(hv_write_hcr, val, 0, 0, 0);
    else
        msr(HCR_EL2, val);
}

void hv_write_hacr(u64 val)
{
    if (gxf_enabled() && !in_gl12())
        gl2_call(hv_write_hacr, val, 0, 0, 0);
    else
        msr(HACR_EL2, val);
}

u64 hv_get_spsr(void)
{
    if (in_gl12())
        return mrs(SYS_IMP_APL_SPSR_GL1);
    else
        return mrs(SPSR_EL2);
}

void hv_set_spsr(u64 val)
{
    if (in_gl12())
        return msr(SYS_IMP_APL_SPSR_GL1, val);
    else
        return msr(SPSR_EL2, val);
}

u64 hv_get_esr(void)
{
    if (in_gl12())
        return mrs(SYS_IMP_APL_ESR_GL1);
    else
        return mrs(ESR_EL2);
}

u64 hv_get_far(void)
{
    if (in_gl12())
        return mrs(SYS_IMP_APL_FAR_GL1);
    else
        return mrs(FAR_EL2);
}

u64 hv_get_afsr1(void)
{
    if (in_gl12())
        return mrs(SYS_IMP_APL_AFSR1_GL1);
    else
        return mrs(AFSR1_EL2);
}

u64 hv_get_elr(void)
{
    if (in_gl12())
        return mrs(SYS_IMP_APL_ELR_GL1);
    else
        return mrs(ELR_EL2);
}

void hv_set_elr(u64 val)
{
    if (in_gl12())
        return msr(SYS_IMP_APL_ELR_GL1, val);
    else
        return msr(ELR_EL2, val);
}

void hv_arm_tick(bool secondary)
{
    if (secondary)
        msr(CNTP_TVAL_EL0, hv_secondary_tick_interval);
    else
        msr(CNTP_TVAL_EL0, hv_tick_interval);
    msr(CNTP_CTL_EL0, CNTx_CTL_ENABLE);
    hv_sprr_timer_arm();
}

/* The core that has become the one to tick: the next tick may still be far away */
void hv_take_over_tick(void)
{
    s32 left = mrs(CNTP_TVAL_EL0);

    if (left > (s64)hv_tick_interval)
        hv_arm_tick(false);
}

void hv_maybe_exit(void)
{
    if (!hv_is_leaving() && !hv_should_exit[smp_id()])
        return;

    /* Before the lock: who has it may wait for this in hv_rendezvous() */
    hv_set_in_guest(smp_id(), false);
    /*
     * As in hv_exc_entry(), an SError stays pending while this core waits for the lock: the one
     * that has it may be printing what was counted. Once the lock is held SErrors are back on,
     * unless one is pending: that one is named, and stays pending.
     */
    sysop("msr daifset, 4");
    hv_lock();
    if (mrs(ISR_EL1) & ISR_A)
        printf("HV: CPU %d leaves the guest with an SError pending\n", smp_id());
    else
        sysop("msr daifclr, 4");
    hv_leave_guest();
}

void hv_tick(struct exc_info *ctx)
{
    hv_wdt_pet();
    iodev_handle_events(uartproxy_iodev);
    /*
     * Only a port the proxy listens on has a host behind it (hv_stop.c). Without one, as when
     * m1n1 has started the guest by itself (selfboot_run.c), uartproxy_iodev is the UART, and
     * a byte there is not a host that wants the guest stopped.
     */
    if (hv_has_host() && iodev_can_read(uartproxy_iodev)) {
        printf("HV: User interrupt\n");
        iodev_console_flush();
        if (hv_pinned_cpu == -1 || hv_pinned_cpu == smp_id())
            hv_exc_proxy(ctx, START_HV, HV_USER_INTERRUPT, NULL);
    }
    hv_vuart_poll();
}

bool hv_is_nested(void)
{
    u64 hcr = mrs(HCR_EL2);
    return (hcr | HCR_NV2 | HCR_NV) == hcr;
}

void hv_enable_genter_trap(void)
{
    hv_write_hacr(mrs(HACR_EL2) | HACR_TRAP_GENTER);
}

void hv_disable_genter_trap(void)
{
    hv_write_hacr(mrs(HACR_EL2) & ~HACR_TRAP_GENTER);
}

void hv_set_genter_trap(bool enabled)
{
    hv_genter_trap_enabled = enabled;
}
