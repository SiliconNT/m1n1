/* SPDX-License-Identifier: GPL-2.0-or-later */

// #define DEBUG_IODEV

#include <stdarg.h>

#include "iodev.h"
#include "hv.h"
#include "memory.h"
#include "smp.h"
#include "string.h"
#include "usb_dwc3.h"
#include "vsprintf.h"

#ifdef DEBUG_IODEV
#define dprintf printf
#else
#define dprintf(...)                                                                               \
    do {                                                                                           \
    } while (0)
#endif

#define CONSOLE_BUFFER_SIZE 8192

extern struct iodev iodev_uart;
extern struct iodev iodev_dockchannel_uart;
extern struct iodev iodev_fb;
extern struct iodev iodev_log;
extern struct iodev iodev_usb_vuart;

/* clang-format off */
struct iodev *iodevs[IODEV_NUM] = {
    [IODEV_UART] = &iodev_uart,
    [IODEV_DOCKCHANNEL_UART] = &iodev_dockchannel_uart,
    [IODEV_FB] = &iodev_fb,
    [IODEV_USB_VUART] = &iodev_usb_vuart,
    [IODEV_LOG] = &iodev_log,
};
/* clang-format on */

char con_buf[CONSOLE_BUFFER_SIZE];
size_t con_wp;
size_t con_rp[IODEV_NUM];

void iodev_register_device(iodev_id_t id, struct iodev *dev)
{
    if (id >= IODEV_MAX)
        return;
    iodevs[id] = dev;
}

struct iodev *iodev_unregister_device(iodev_id_t id)
{
    if (id < IODEV_USB0 || id >= IODEV_MAX)
        return NULL;

    struct iodev *dev = iodevs[id];
    iodevs[id] = NULL;
    return dev;
}

ssize_t iodev_can_read(iodev_id_t id)
{
    if (!iodevs[id] || !iodevs[id]->ops->can_read)
        return 0;

    if (mmu_active())
        spin_lock(&iodevs[id]->lock);
    ssize_t ret = iodevs[id]->ops->can_read(iodevs[id]->opaque);
    if (mmu_active())
        spin_unlock(&iodevs[id]->lock);
    return ret;
}

bool iodev_can_write(iodev_id_t id)
{
    if (!iodevs[id] || !iodevs[id]->ops->can_write)
        return false;

    if (mmu_active())
        spin_lock(&iodevs[id]->lock);
    bool ret = iodevs[id]->ops->can_write(iodevs[id]->opaque);
    if (mmu_active())
        spin_unlock(&iodevs[id]->lock);
    return ret;
}

ssize_t iodev_read(iodev_id_t id, void *buf, size_t length)
{
    if (!iodevs[id] || !iodevs[id]->ops->read)
        return -1;

    if (mmu_active())
        spin_lock(&iodevs[id]->lock);
    ssize_t ret = iodevs[id]->ops->read(iodevs[id]->opaque, buf, length);
    if (mmu_active())
        spin_unlock(&iodevs[id]->lock);
    return ret;
}

ssize_t iodev_write(iodev_id_t id, const void *buf, size_t length)
{
    if (!iodevs[id] || !iodevs[id]->ops->write)
        return -1;

    if (mmu_active())
        spin_lock(&iodevs[id]->lock);
    ssize_t ret = iodevs[id]->ops->write(iodevs[id]->opaque, buf, length);
    if (mmu_active())
        spin_unlock(&iodevs[id]->lock);
    return ret;
}

ssize_t iodev_queue(iodev_id_t id, const void *buf, size_t length)
{
    if (!iodevs[id] || !iodevs[id]->ops->queue)
        return iodev_write(id, buf, length);

    if (mmu_active())
        spin_lock(&iodevs[id]->lock);
    ssize_t ret = iodevs[id]->ops->queue(iodevs[id]->opaque, buf, length);
    if (mmu_active())
        spin_unlock(&iodevs[id]->lock);
    return ret;
}

void iodev_flush(iodev_id_t id)
{
    if (!iodevs[id] || !iodevs[id]->ops->flush)
        return;

    if (mmu_active())
        spin_lock(&iodevs[id]->lock);
    iodevs[id]->ops->flush(iodevs[id]->opaque);
    if (mmu_active())
        spin_unlock(&iodevs[id]->lock);
}

void iodev_lock(iodev_id_t id)
{
    if (!iodevs[id])
        return;

    if (mmu_active())
        spin_lock(&iodevs[id]->lock);
}

void iodev_unlock(iodev_id_t id)
{
    if (!iodevs[id])
        return;

    if (mmu_active())
        spin_unlock(&iodevs[id]->lock);
}

int in_iodev = 0;

static DECLARE_SPINLOCK(console_lock);

/* The console lock, or iodev_stuck() once IODEV_STUCK_US have gone by without it */
static void console_lock_take(void)
{
    breadcrumb('L');
    if (!spin_lock_until(&console_lock, timeout_calculate(IODEV_STUCK_US)))
        iodev_stuck("the console lock, which CPU %ld has",
                    __atomic_load_n(&console_lock.lock, __ATOMIC_RELAXED));
    breadcrumb('l');
}

static void _iodev_console_write_helper(iodev_id_t iod, char prefix, const void *buf, size_t length)
{
    if (!length)
        return;
    if (!(iodevs[iod]->usage & USAGE_CONSOLE))
        return;

    iodevs[iod]->ops->write(iodevs[iod]->opaque, &prefix, 1);
    iodevs[iod]->ops->write(iodevs[iod]->opaque, buf, length);
}

void iodev_console_write(const void *buf, size_t length)
{
    bool do_lock = mmu_active();

    if (!do_lock && !is_boot_cpu()) {
        _iodev_console_write_helper(IODEV_UART, '*', buf, length);
        _iodev_console_write_helper(IODEV_DOCKCHANNEL_UART, '*', buf, length);
        return;
    }

    if (do_lock)
        console_lock_take();

    /*
     * From within a console write or handling events: the screen too, for what USB prints of
     * itself when it is stuck (usb_dwc3_handle_events())
     */
    if (in_iodev) {
        _iodev_console_write_helper(IODEV_UART, '+', buf, length);
        _iodev_console_write_helper(IODEV_DOCKCHANNEL_UART, '+', buf, length);
        _iodev_console_write_helper(IODEV_FB, '+', buf, length);

        if (do_lock)
            spin_unlock(&console_lock);
        return;
    }
    in_iodev++;

    dprintf("  iodev_console_write() wp=%d\n", con_wp);
    for (iodev_id_t id = 0; id < IODEV_NUM; id++) {
        if (!iodevs[id])
            continue;

        if (!(iodevs[id]->usage & USAGE_CONSOLE)) {
            /* Drop buffer */
            con_rp[id] = con_wp + length;
            continue;
        }

        if (!iodev_can_write(id))
            continue;

        if (con_wp > CONSOLE_BUFFER_SIZE)
            con_rp[id] = max(con_wp - CONSOLE_BUFFER_SIZE, con_rp[id]);

        dprintf("  rp=%d\n", con_rp[id]);
        // Flush existing buffer to device if possible
        while (con_rp[id] < con_wp) {
            size_t buf_rp = con_rp[id] % CONSOLE_BUFFER_SIZE;
            size_t block = min(con_wp - con_rp[id], CONSOLE_BUFFER_SIZE - buf_rp);

            dprintf("  write buf %d\n", block);
            ssize_t ret = iodev_write(id, &con_buf[buf_rp], block);

            if (ret <= 0)
                goto next_dev;

            con_rp[id] += ret;
        }

        const u8 *p = buf;
        size_t wrote = 0;

        // Write the current buffer
        while (wrote < length) {
            ssize_t ret = iodev_write(id, p, length - wrote);

            if (ret <= 0)
                goto next_dev;

            con_rp[id] += ret;
            wrote += ret;
            p += ret;
        }

    next_dev:;
    }

    // Update console buffer

    if (length > CONSOLE_BUFFER_SIZE) {
        buf += (length - CONSOLE_BUFFER_SIZE);
        con_wp += (length - CONSOLE_BUFFER_SIZE);
        length = CONSOLE_BUFFER_SIZE;
    }

    while (length) {
        size_t buf_wp = con_wp % CONSOLE_BUFFER_SIZE;
        size_t block = min(length, CONSOLE_BUFFER_SIZE - buf_wp);
        memcpy(&con_buf[buf_wp], buf, block);
        buf += block;
        con_wp += block;
        length -= block;
    }

    in_iodev--;
    if (do_lock)
        spin_unlock(&console_lock);
}

void iodev_handle_events(iodev_id_t id)
{
    bool do_lock = mmu_active();

    if (do_lock)
        console_lock_take();

    if (in_iodev) {
        if (do_lock)
            spin_unlock(&console_lock);
        return;
    }

    in_iodev++;

    if (iodevs[id]->ops->handle_events)
        iodevs[id]->ops->handle_events(iodevs[id]->opaque);

    in_iodev--;

    if (iodev_can_write(id))
        iodev_console_write(NULL, 0);

    if (do_lock)
        spin_unlock(&console_lock);
}

void iodev_console_kick(void)
{
    iodev_console_write(NULL, 0);

    for (iodev_id_t id = 0; id < IODEV_NUM; id++) {
        if (!iodevs[id])
            continue;
        if (!(iodevs[id]->usage & USAGE_CONSOLE))
            continue;

        iodev_handle_events(id);
    }
}

void iodev_console_flush(void)
{
    for (iodev_id_t id = 0; id < IODEV_NUM; id++) {
        if (!iodevs[id])
            continue;
        if (!(iodevs[id]->usage & USAGE_CONSOLE))
            continue;

        iodev_flush(id);
    }
}

void iodev_set_usage(iodev_id_t id, iodev_usage_t usage)
{
    if (iodevs[id])
        iodevs[id]->usage = usage;
}

iodev_usage_t iodev_get_usage(iodev_id_t id)
{
    if (iodevs[id])
        return iodevs[id]->usage;
    return 0;
}

void *iodev_get_opaque(iodev_id_t id)
{
    if (id >= IODEV_MAX || !iodevs[id])
        return NULL;

    return iodevs[id]->opaque;
}

void iodev_reset_rp(iodev_id_t id)
{
    if (id < IODEV_MAX)
        con_rp[id] = 0;
}

/*
 * m1n1 has waited IODEV_STUCK_US for what (SiliconNT docs/design/stop-guest.md): every core of
 * the guest is called back to EL2, and the screen shows what was waited for, where each core
 * went last, who has which lock and how the USB controllers m1n1 talks over are. Then this
 * core halts, until the owner holds the power button. If a core does not come back, the screen
 * is still the guest's, and this core halts at once.
 */
void iodev_stuck(const char *fmt, ...)
{
    s64 console_owner = __atomic_load_n(&console_lock.lock, __ATOMIC_RELAXED);
    bool usb_used[IODEV_MAX] = {false};
    char what[128];
    va_list args;

    va_start(args, fmt);
    vsnprintf(what, sizeof(what), fmt, args);
    va_end(args);

    enum hv_cores cores = hv_stop_cores();
    /* From here on not even an SError is taken: m1n1 would restart on one (hv_stop.c) */
    sysop("msr daifset, #0xf");
    if (cores == HV_CORES_MISSING)
        hv_stop_halt();

    /*
     * The console is this core's, whoever had it and wherever that core was in it, so that what
     * it kept comes on the screen first. It is on the screen and the UARTs only: USB may be what
     * is stuck. The USB ports m1n1 talks over are reported below; the virtual UART is on one of
     * them.
     */
    __atomic_store_n(&console_lock.lock, smp_id(), __ATOMIC_RELAXED);
    console_lock.count = 1;
    in_iodev = 0;
    for (iodev_id_t id = IODEV_USB_VUART; id < IODEV_MAX; id++) {
        if (!iodevs[id])
            continue;
        usb_used[id] = iodevs[id]->usage != 0;
        iodevs[id]->usage &= ~USAGE_CONSOLE;
    }
    hv_take_screen();

    /* At most 77 characters to a line: the console of the M4 has 78 columns */
    printf("m1n1 is stuck: it waited %d s for %s\n", IODEV_STUCK_US / 1000000, what);
    for (int cpu = 0; cpu < MAX_CPUS; cpu++) {
        char crumbs[9];

        if (!smp_has_cpu(cpu))
            continue;
        breadcrumbs_of(cpu, crumbs);
        printf("CPU %d: breadcrumbs \"%s\", spin table at %ld, in call 0x%lx\n", cpu, crumbs,
               smp_call_count(cpu), smp_current_call(cpu));
    }
    printf("console lock: CPU %ld\n", console_owner);
    for (iodev_id_t id = 0; id < IODEV_NUM; id++) {
        s64 owner = iodevs[id] ? __atomic_load_n(&iodevs[id]->lock.lock, __ATOMIC_RELAXED) : -1;

        if (owner != -1)
            printf("lock of iodev %d: CPU %ld\n", id, owner);
    }
    for (iodev_id_t id = IODEV_USB0; id < IODEV_MAX; id++)
        if (usb_used[id])
            usb_dwc3_report(iodevs[id]->opaque);
    if (cores == HV_CORES_IN_EL2)
        hv_report_cpus();

    hv_stop_halt();
}
