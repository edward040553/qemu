/*
 * TC4x watchdog timer unit (TC4Dx UM v1.1, chapter 41).
 *
 * Password/timer protection, shadow configuration and eight independent
 * watchdogs. Alarm and wakeup outputs are provided for SMU/power integration;
 * an alarm alone does not imply a system reset. Bus-APU/PROT enforcement and
 * OCDS suspend are not implemented.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "target/tricore/boot-failure-trace.h"
#include "hw/core/cpu.h"
#include "qemu/error-report.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/tricore/tc4x_wtu.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/runstate.h"

#define WDT_D   (1u << 0)
#define WDT_TOM (1u << 1)
#define WDT_OE  (1u << 2)
#define WDT_AE  (1u << 3)
#define WDT_UR  (1u << 6)
#define WDT_PA  (1u << 7)
#define WDT_TC  (1u << 8)
#define WDT_CFG_MASK 0xfffffff1u


/* Isolated diagnostic only. Bounded history, printed only on exit. */
static struct {
    int64_t now, epoch;
    uint64_t hz;
    unsigned n, kind, value, ctrla, ctrlb, stat, counter, pc[6];
} wtu_history[256];
static unsigned wtu_history_count;
static int wtu_history_enabled = -1;
static void wtu_history_dump(void)
{
    for (unsigned i = 0; i < wtu_history_count; i++) {
        fprintf(stderr, "WTUHIST now=%" PRId64 " epoch=%" PRId64
                " hz=%" PRIu64 " n=%u kind=%x value=%08x a=%08x b=%08x"
                " stat=%08x counter=%x pc=%08x,%08x,%08x,%08x,%08x,%08x\n",
                wtu_history[i].now, wtu_history[i].epoch, wtu_history[i].hz,
                wtu_history[i].n, wtu_history[i].kind, wtu_history[i].value,
                wtu_history[i].ctrla, wtu_history[i].ctrlb, wtu_history[i].stat,
                wtu_history[i].counter, wtu_history[i].pc[0], wtu_history[i].pc[1],
                wtu_history[i].pc[2], wtu_history[i].pc[3],
                wtu_history[i].pc[4], wtu_history[i].pc[5]);
    }
}
static void wtu_history_record(TC4xWtuState *s, unsigned n,
                               unsigned kind, unsigned value)
{
    CPUState *cpu;
    unsigned i;
    TC4xWdtState *w = &s->wdt[n];
    if (wtu_history_enabled < 0) {
        wtu_history_enabled = getenv("TC4X_WTU_HISTORY") != NULL;
        if (wtu_history_enabled) {
            atexit(wtu_history_dump);
        }
    }
    if (!wtu_history_enabled || wtu_history_count == ARRAY_SIZE(wtu_history)) {
        return;
    }
    i = wtu_history_count++;
    wtu_history[i].now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    wtu_history[i].epoch = w->epoch;
    wtu_history[i].hz = clock_get_hz(s->fspb);
    wtu_history[i].n = n;
    wtu_history[i].kind = kind;
    wtu_history[i].value = value;
    wtu_history[i].ctrla = w->ctrla;
    wtu_history[i].ctrlb = w->ctrlb;
    wtu_history[i].stat = w->stat;
    wtu_history[i].counter = w->counter;
    CPU_FOREACH(cpu) {
        if (cpu->cpu_index < 6) {
            wtu_history[i].pc[cpu->cpu_index] = CPU_GET_CLASS(cpu)->get_pc(cpu);
        }
    }
}

static unsigned wdt_divisor(TC4xWdtState *w)
{
    static const unsigned div[] = { 16384, 256, 64, 0 };
    return div[(w->stat >> 4) & 3];
}

static void wtu_outputs(TC4xWtuState *s)
{
    bool combined = false;

    for (unsigned n = 0; n < 8; n++) {
        bool alarm = s->wdt[n].stat & (WDT_AE | WDT_OE);

        qemu_set_irq(s->alarm[n], alarm);
        if (n != 6) {
            combined |= alarm;
        }
        if (n < 7) {
            qemu_set_irq(s->wakeup[n], s->wdt[n].counter >= 0x8000);
        }
    }
    qemu_set_irq(s->alarm[8], combined);
}

static void wtu_sync(TC4xWtuState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned n = 0; n < 8; n++) {
        TC4xWdtState *w = &s->wdt[n];
        unsigned div = wdt_divisor(w);
        uint64_t ticks, elapsed, count;

        if ((w->stat & WDT_D) || !div || !clock_is_enabled(s->fspb)) {
            continue;
        }
        ticks = clock_ns_to_ticks(s->fspb, now - w->epoch);
        elapsed = ticks - w->ticks + w->phase;
        w->ticks = ticks;
        w->phase = elapsed % div;
        count = elapsed / div;
        if (count >= 0x10000 - w->counter) {
            uint32_t reload = w->ctrlb >> 16;

            count -= 0x10000 - w->counter;
            if (!(w->stat & WDT_OE)) {
                wtu_history_record(s, n, 0x100, 0);
                tricore_boot_failure_trace(NULL, "wtu-overflow", n);
            }
            w->stat |= WDT_OE;
            w->counter = reload + count % (0x10000 - reload);
        } else {
            w->counter += count;
        }
    }
    wtu_outputs(s);
}

static void wtu_schedule(TC4xWtuState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t earliest = INT64_MAX;

    timer_del(s->timer);
    if (!clock_is_enabled(s->fspb)) {
        return;
    }
    for (unsigned n = 0; n < 8; n++) {
        TC4xWdtState *w = &s->wdt[n];
        unsigned div = wdt_divisor(w);
        uint64_t delta, ticks, ns;
        uint32_t boundary = n < 7 && w->counter < 0x8000 ? 0x8000 : 0x10000;

        if ((w->stat & WDT_D) || !div) {
            continue;
        }
        delta = (uint64_t)(boundary - w->counter) * div - w->phase;
        if (delta > UINT64_MAX - w->ticks) {
            continue;
        }
        ticks = w->ticks + delta;
        ns = clock_ticks_to_ns(s->fspb, ticks);
        if (ns >= INT64_MAX - w->epoch) {
            continue;
        }
        if (clock_ns_to_ticks(s->fspb, ns) < ticks) {
            ns++;
        }
        earliest = MIN(earliest, MAX(now + 1, w->epoch + ns));
    }
    if (earliest != INT64_MAX) {
        timer_mod(s->timer, earliest);
    }
}

/* Watchdog counters must not age while the guest is not executing.  Without
 * icount the virtual clock follows host time, so a machine started with -S
 * (or paused at any point) would let the reset-default watchdogs expire
 * before the guest runs a single instruction. */
static void wtu_vm_state(void *opaque, bool running, RunState state)
{
    TC4xWtuState *s = TC4X_WTU(opaque);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (running) {
        if (s->paused_ns) {
            int64_t delta = now - s->paused_ns;

            for (unsigned n = 0; n < 8; n++) {
                s->wdt[n].epoch += delta;
            }
            if (getenv("TC49_DIAG")) {
                error_report("tc4x-wtu: vm resume, skipped %lld ms of "
                             "non-guest time", (long long)(delta / 1000000));
            }
            s->paused_ns = 0;
        }
        wtu_schedule(s);
    } else {
        wtu_sync(s);
        timer_del(s->timer);
        s->paused_ns = now;
    }
}

static void wtu_tick(void *opaque)
{
    TC4xWtuState *s = opaque;

    wtu_sync(s);
    wtu_schedule(s);
}

static void wdt_reload(TC4xWdtState *w, uint32_t value)
{
    w->counter = value;
    w->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    w->ticks = 0;
    w->phase = 0;
}

static unsigned wdt_next_password(unsigned pw)
{
    /* UM figure 972 includes the constant-one feedback input. */
    unsigned bit = ((pw >> 14) ^ (pw >> 13) ^ (pw >> 12) ^ (pw >> 2) ^ 1) & 1;
    return ((pw << 1) | bit) & 0x7fff;
}

static void wdt_ctrla(TC4xWtuState *s, TC4xWdtState *w, uint32_t value)
{
    if (w->ctrla & 1) {
        unsigned expected = w->ctrla >> 1;
        unsigned estimate = (~value >> 16) & 0xffff;
        unsigned tolerance = (w->stat >> 9) & 0x7f;

        if (w->stat & WDT_PA) {
            expected = wdt_next_password(expected);
        }
        if (((value >> 1) & 0x7fff) != expected ||
            ((w->stat & WDT_TC) &&
             (estimate + tolerance < w->counter ||
              estimate > w->counter + tolerance))) {
            w->stat |= WDT_AE;
            return;
        }
        w->ctrla = (expected << 1) | 1;
        if (!(value & 1) &&
            !((w->stat & WDT_UR) && (w->smufsp & ~s->smu_run))) {
            w->ctrla &= ~1u;
            w->stat = (w->stat & ~WDT_D) | WDT_TOM;
            wdt_reload(w, 0xfffc);
        }
        /* A locked check access never reloads the timer. */
    } else if (value & 1) {
        /* Commit-and-lock ignores the supplied password and time estimate. */
        w->ctrla |= 1;
        w->stat = w->ctrlb & 0xfff1;
        wdt_reload(w, w->ctrlb >> 16);
    } else {
        w->ctrla = value & 0xfffe;
    }
}

static int wtu_decode(hwaddr offset, unsigned *reg)
{
    static const unsigned bases[8] = {
        0x18, 0x48, 0x78, 0xa8, 0xd8, 0x108, 0x150, 0x184,
    };

    for (unsigned n = 0; n < 8; n++) {
        if (offset >= bases[n] && offset < bases[n] + 0x30) {
            *reg = offset - bases[n];
            return n;
        }
    }
    return -1;
}

static uint32_t wtu_read_word(TC4xWtuState *s, hwaddr offset)
{
    unsigned reg;
    int n = wtu_decode(offset, &reg);
    TC4xWdtState *w;

    if (offset == 8) {
        return 0x00edc001;
    }
    if (n < 0) {
        return 0;
    }
    wtu_sync(s);
    w = &s->wdt[n];
    if (reg < 0x1c) {
        return w->access[reg / 4];
    }
    switch (reg) {
    case 0x20: return w->smufsp;
    case 0x24: return w->ctrla ^ 0xfe;
    case 0x28: return w->ctrlb;
    case 0x2c: return w->stat | (w->counter << 16);
    default: return 0;
    }
}

static uint64_t wtu_read(void *opaque, hwaddr offset, unsigned size)
{
    uint32_t value = wtu_read_word(opaque, offset & ~3ULL);

    return (value >> ((offset & 3) * 8)) & (UINT32_MAX >> (32 - size * 8));
}

static void wtu_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    TC4xWtuState *s = opaque;
    unsigned reg;
    int n = wtu_decode(offset & ~3ULL, &reg);
    TC4xWdtState *w;

    if (n < 0) {
        return;
    }
    wtu_sync(s);
    w = &s->wdt[n];
    if (size < 4) {
        unsigned shift = (offset & 3) * 8;
        uint32_t mask = (UINT32_MAX >> (32 - size * 8)) << shift;
        uint32_t old = wtu_read_word(s, offset & ~3ULL);

        /* Retained byte lanes contain the actual password, not its inverted
         * read view. TCVI is write-only and contributes zero on absent lanes. */
        if (reg == 0x24) {
            old ^= 0xfe;
        }
        value = (old & ~mask) | ((value << shift) & mask);
    }
    wtu_history_record(s, n, reg, value);
    switch (reg) {
    case 0:
        /* Register storage only: owner/state access checks need bus tags. */
        if (value & 8) {
            w->access[0] = (w->access[0] & ~7u) | (value & 7);
        }
        if (value & (1u << 31)) {
            w->access[0] = (w->access[0] & 7) | (value & 0x7fff0000);
        }
        break;
    case 4:
        w->access[1] = value & (n < 6 ? (0x10000000 | (3u << (2 * n))) :
                               n == 6 ? 0x10003000 : UINT32_MAX);
        break;
    case 8: w->access[2] = n == 7 ? value & 0xff : 0; break;
    case 0xc: w->access[3] = value; break;
    case 0x10: w->access[4] = value & 0xff; break;
    case 0x14: case 0x18: w->access[reg / 4] = value & 0x00ff00ff; break;
    case 0x20: w->smufsp = value & 0x1f; break;
    case 0x24: wdt_ctrla(s, w, value); break;
    case 0x28:
        if (w->ctrla & 1) {
            w->stat |= WDT_AE;
        } else {
            w->ctrlb = value & WDT_CFG_MASK;
            if ((value & 0x30) == 0x30) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "tc4x-wtu: reserved watchdog divisor\n");
            }
        }
        break;
    default: break;
    }
    wtu_outputs(s);
    wtu_schedule(s);
}

static const MemoryRegionOps wtu_ops = {
    .read = wtu_read, .write = wtu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void wtu_clock_changed(void *opaque, ClockEvent event)
{
    TC4xWtuState *s = opaque;

    if (event == ClockPreUpdate) {
        wtu_sync(s);
        for (unsigned n = 0; n < 8; n++) {
            s->wdt[n].epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            s->wdt[n].ticks = 0;
        }
    } else {
        wtu_schedule(s);
    }
}

static void wtu_smu_run(void *opaque, int n, int level)
{
    TC4xWtuState *s = opaque;

    s->smu_run = (s->smu_run & ~(1u << n)) | (!!level << n);
}

static void wtu_reset(DeviceState *dev)
{
    TC4xWtuState *s = TC4X_WTU(dev);

    memset(s->wdt, 0, sizeof(s->wdt));
    s->smu_run = 0;
    for (unsigned n = 0; n < 8; n++) {
        TC4xWdtState *w = &s->wdt[n];

        w->access[0] = n == 6 ? 0x4c000000 : 0;
        w->access[1] = n < 6 ? (0x10000000 | (3u << (2 * n))) :
                       n == 6 ? 0x3000 : UINT32_MAX;
        w->access[2] = n == 7 ? 0xff : 0;
        w->access[3] = UINT32_MAX;
        w->access[4] = 0xff;
        w->access[5] = w->access[6] = 0x00ff00ff;
        w->smufsp = n < 6 ? 1 : n == 6 ? 0x10 : 0x1f;
        w->ctrla = 0xf9;
        w->ctrlb = 0xfffc0001;
        /* Match the register tables' state after Boot Firmware handoff. */
        if (s->boot_firmware && (n == 0 || n == 7)) {
            w->ctrlb &= ~WDT_D;
        }
        w->stat = w->ctrlb & 0xffff;
        wdt_reload(w, 0xfffc);
        wtu_history_record(s, n, 0x200, 0);
    }
    wtu_outputs(s);
    wtu_schedule(s);
}

static void wtu_init(Object *obj)
{
    TC4xWtuState *s = TC4X_WTU(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, wtu_tick, s);
    s->vm_change = qemu_add_vm_change_state_handler(wtu_vm_state, s);
    s->fspb = qdev_init_clock_in(DEVICE(s), "fspb", wtu_clock_changed, s,
                                ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &wtu_ops, s, TYPE_TC4X_WTU, 0x800);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    qdev_init_gpio_out_named(DEVICE(s), s->alarm, "alarm", 9);
    qdev_init_gpio_out_named(DEVICE(s), s->wakeup, "wakeup", 7);
    qdev_init_gpio_in_named(DEVICE(s), wtu_smu_run, "smu-run", 5);
}

static void wtu_finalize(Object *obj)
{
    TC4xWtuState *s = TC4X_WTU(obj);

    qemu_del_vm_change_state_handler(s->vm_change);
    timer_free(s->timer);
}

static int wtu_pre_save(void *opaque)
{
    wtu_sync(opaque);
    return 0;
}

static int wtu_post_load(void *opaque, int version_id)
{
    TC4xWtuState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->smu_run & ~0x1f) {
        return -EINVAL;
    }
    for (unsigned n = 0; n < 8; n++) {
        TC4xWdtState *w = &s->wdt[n];
        unsigned div = wdt_divisor(w);

        if (w->ctrla > 0xffff || (w->ctrlb & ~WDT_CFG_MASK) ||
            w->stat > 0xffff || w->counter > 0xffff ||
            w->phase >= (div ? div : 16384) || w->smufsp > 0x1f ||
            w->epoch < 0 || w->epoch > now ||
            (clock_is_enabled(s->fspb) &&
             w->ticks > clock_ns_to_ticks(s->fspb, now - w->epoch)) ||
            (!!(w->stat & WDT_TOM) == !!(w->ctrla & 1)) ||
            ((w->stat & WDT_TOM) && (w->stat & WDT_D))) {
            return -EINVAL;
        }
    }
    wtu_sync(s);
    wtu_schedule(s);
    return 0;
}

static const VMStateDescription vmstate_wdt = {
    .name = "tc4x-wtu/wdt", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(access, TC4xWdtState, 7),
        VMSTATE_UINT32(smufsp, TC4xWdtState),
        VMSTATE_UINT32(ctrla, TC4xWdtState),
        VMSTATE_UINT32(ctrlb, TC4xWdtState),
        VMSTATE_UINT32(stat, TC4xWdtState),
        VMSTATE_UINT32(counter, TC4xWdtState),
        VMSTATE_UINT32(phase, TC4xWdtState),
        VMSTATE_UINT64(ticks, TC4xWdtState),
        VMSTATE_INT64(epoch, TC4xWdtState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_wtu = {
    .name = TYPE_TC4X_WTU, .version_id = 1, .minimum_version_id = 1,
    .pre_save = wtu_pre_save, .post_load = wtu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fspb, TC4xWtuState),
        VMSTATE_UINT8(smu_run, TC4xWtuState),
        VMSTATE_STRUCT_ARRAY(wdt, TC4xWtuState, 8, 1, vmstate_wdt, TC4xWdtState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property wtu_properties[] = {
    DEFINE_PROP_BOOL("boot-firmware", TC4xWtuState, boot_firmware, false),
};

static void wtu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_wtu;
    device_class_set_legacy_reset(dc, wtu_reset);
    device_class_set_props(dc, wtu_properties);
}

static const TypeInfo wtu_info = {
    .name = TYPE_TC4X_WTU, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xWtuState), .instance_init = wtu_init,
    .instance_finalize = wtu_finalize, .class_init = wtu_class_init,
};

static void wtu_register_types(void)
{
    type_register_static(&wtu_info);
}
type_init(wtu_register_types)
