/*
 * TC4Z SENT common control, timestamp, interrupt pulses and watchdogs.
 * External SENT/SPC signals and protocol decoding are not implemented.
 * No receive data or successful transmission is synthesized without input.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_sent.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define REG(s, off) ((s)->regs[(off) / 4])
#define CH(s, n, off) REG(s, 0x100 + (n) * 0x40 + (off))
#define WDI (1U << 13)

static uint64_t sent_period(TC4xSentState *s, unsigned counter)
{
    uint32_t fdr = REG(s, 0x40), step = fdr & 1023;
    uint64_t period = clock_get(s->fclock) >> 16;

    if (REG(s, 0) & 2) {
        return 0;
    }
    switch ((fdr >> 14) & 3) {
    case 1:
        period *= 1024 - step;
        break;
    case 2:
        period = step ? muldiv64(period, 1024, step) : 0;
        break;
    default: return 0;
    }
    if (counter == 15) {
        return period * (REG(s, 0x4c) + 1);
    }
    /* Watchdog ticks use the nominal calibration length, not measured DIVM. */
    period *= CH(s, counter, 0) + 1;
    return muldiv64(period, CH(s, counter, 4), 56);
}

static void sent_event(TC4xSentState *s, unsigned n, uint32_t flags)
{
    static const uint8_t group[] = {
        0, 1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 6, 5, 7,
    };
    unsigned nodes = 0;

    flags &= 0x3fff;
    CH(s, n, 0x20) |= flags;
    flags &= CH(s, n, 0x2c);
    for (unsigned bit = 0; bit < 14; bit++) {
        if (flags & (1U << bit)) {
            unsigned node = (CH(s, n, 0x30) >> (group[bit] * 4)) & 15;
            if (node < 10) {
                nodes |= 1U << node;
            }
        }
    }
    for (unsigned i = 0; i < 10; i++) {
        if (nodes & (1U << i)) {
            qemu_irq_pulse(s->irq[i]);
        }
    }
}

static bool sent_wdt_running(TC4xSentState *s, unsigned n)
{
    return CH(s, n, 0x34) && !(CH(s, n, 0x20) & WDI);
}

static void sent_sync(TC4xSentState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t elapsed = MAX(now - s->epoch, 0);

    s->epoch = now;
    for (unsigned n = 0; n < 16; n++) {
        uint64_t period = sent_period(s, n);
        uint64_t lo = elapsed << 16, hi = elapsed >> 48;

        if (!period || (n < 15 && !sent_wdt_running(s, n))) {
            continue;
        }
        lo += s->fraction[n];
        hi += lo < s->fraction[n];
        s->fraction[n] = divu128(&lo, &hi, period);
        if (n == 15) {
            REG(s, 0x48) += lo;
        } else if (lo >= CH(s, n, 0x34) - s->wdt_count[n]) {
            s->wdt_count[n] = CH(s, n, 0x34);
            sent_event(s, n, WDI);
        } else {
            s->wdt_count[n] += lo;
        }
    }
}

static void sent_schedule(TC4xSentState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), next = INT64_MAX;

    if (!(REG(s, 0) & 2) && clock_get(s->fclock) &&
        (REG(s, 0xc) & REG(s, 0x10) & 1) && !REG(s, 0x14)) {
        if (s->reset_due < 0) {
            s->reset_due = now + MAX(1, clock_ticks_to_ns(s->fclock, 4));
        }
        next = s->reset_due;
    } else {
        s->reset_due = -1;
    }
    for (unsigned n = 0; n < 15; n++) {
        uint64_t period = sent_period(s, n), lo, hi, delay;

        if (!period || !sent_wdt_running(s, n)) {
            continue;
        }
        mulu64(&lo, &hi, period, CH(s, n, 0x34) - s->wdt_count[n]);
        hi -= lo < s->fraction[n];
        lo -= s->fraction[n];
        if (hi >> 15) {
            continue;
        }
        delay = (hi << 48) | (lo >> 16);
        delay += !!(lo & 0xffff);
        delay = MAX(delay, 1);
        if (delay < INT64_MAX - now) {
            next = MIN(next, now + delay);
        }
    }
    if (next == INT64_MAX) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, next);
    }
}

static void sent_kernel_reset(TC4xSentState *s)
{
    memset(&REG(s, 0x40), 0, sizeof(s->regs) - 0x40);
    memset(s->wdt_count, 0, sizeof(s->wdt_count));
    memset(s->fraction, 0, sizeof(s->fraction));
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->reset_due = -1;
    timer_del(s->timer);
}

static void sent_tick(void *opaque)
{
    TC4xSentState *s = opaque;

    sent_sync(s);
    if (s->reset_due >= 0 &&
        s->reset_due <= qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
        sent_kernel_reset(s);
        REG(s, 0x14) = 1;
    }
    sent_schedule(s);
}

static uint32_t sent_mask(hwaddr off)
{
    if (off >= 0x100 && off < 0x4c0) {
        switch (off & 0x3f) {
        case 0: return 0xfff;
        case 4: return 0xffff;
        case 8: return 0x1fffff;
        case 0x14: return 0x100fc3f3;
        case 0x18: return 0x7fff;
        case 0x1c: case 0x30: return UINT32_MAX;
        case 0x2c: return 0x3fff;
        case 0x34: return 0xffff;
        default: return 0;
        }
    }
    switch (off) {
    case 0: return 9;
    case 4: return 0x0f000000;
    case 0xc: return 0xf01;
    case 0x20: case 0x28: return UINT32_MAX;
    case 0x24: case 0x2c: return 0xff;
    case 0x30: case 0x34: return 0x00ff00ff;
    case 0x40: return 0xc3ff;
    case 0x4c: return 0xfffff;
    default: return 0;
    }
}

static uint64_t sent_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xSentState *s = opaque;
    hwaddr off = offset & ~3ULL;
    uint32_t value;

    sent_sync(s);
    value = REG(s, off);
    if (off == 0x44) {
        value = 0;
        for (unsigned n = 0; n < 15; n++) {
            if (CH(s, n, 0x20) & CH(s, n, 0x2c)) {
                value |= 1U << n;
            }
        }
    } else if (off >= 0x100 && off < 0x4c0 && (off & 0x3f) == 0xc) {
        value = CH(s, (off - 0x100) / 0x40, 8) & 1 ? 0x10 : 0;
    }
    return value >> ((offset & 3) * 8);
}

static void sent_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    TC4xSentState *s = opaque;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;
    hwaddr off = offset & ~3ULL;
    uint32_t mask = sent_mask(off) & lanes, old;

    sent_sync(s);
    old = REG(s, off);
    value <<= shift;
    if (off >= 0x100 && off < 0x4c0) {
        unsigned n = (off - 0x100) / 0x40;
        switch (off & 0x3f) {
        case 0x24:
            sent_event(s, n, value);
            break;
        case 0x28:
            CH(s, n, 0x20) &= ~(value & 0x3fff);
            if (value & WDI) {
                s->wdt_count[n] = 0;
                s->fraction[n] = 0;
            }
            break;
        default:
            REG(s, off) = (old & ~mask) | (value & mask);
            if ((off & 0x3f) == 0x34) {
                s->wdt_count[n] = 0;
                s->fraction[n] = 0;
            } else if ((off & 0x3f) == 0 || (off & 0x3f) == 4) {
                s->fraction[n] = 0;
            } else if ((off & 0x3f) == 0x18 && (value & 0xc0)) {
                qemu_log_mask(LOG_UNIMP, "tc4x-sent: SPC unsupported\n");
            }
            break;
        }
    } else {
        switch (off) {
        case 0:
            REG(s, 0) = (old & ~mask) | (value & mask);
            REG(s, 0) = (REG(s, 0) & ~2U) | ((REG(s, 0) & 1) << 1);
            break;
        case 4:
            if (value & (1U << 28)) {
                REG(s, off) = (old & ~mask) | (value & mask);
            }
            break;
        case 0xc:
            REG(s, off) = (old & (1 | ~mask)) | (value & mask);
            break;
        case 0x10:
            REG(s, off) |= value & 1;
            if (value & (1U << 31)) {
                REG(s, 0xc) &= ~1U;
                REG(s, 0x10) = REG(s, 0x14) = 0;
            }
            break;
        case 0x18: case 0x1c:
            if (value & 8) {
                REG(s, off) = (old & ~7U) | (value & 7);
            }
            if (value & (1U << 31)) {
                mask = lanes & 0x7fff0000;
                REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
            }
            break;
        default:
            REG(s, off) = (old & ~mask) | (value & mask);
            if (off == 0x4c) {
                REG(s, 0x48) = 0;
                s->fraction[15] = 0;
            } else if (off == 0x40) {
                memset(s->fraction, 0, sizeof(s->fraction));
            }
            break;
        }
    }
    sent_schedule(s);
}

static void sent_clock_changed(void *opaque, ClockEvent event)
{
    TC4xSentState *s = opaque;
    if (event == ClockPreUpdate) {
        sent_sync(s);
    } else {
        memset(s->fraction, 0, sizeof(s->fraction));
        s->reset_due = -1;
        sent_schedule(s);
    }
}

static void sent_reset(DeviceState *dev)
{
    TC4xSentState *s = TC4X_SENT(dev);
    memset(s->regs, 0, sizeof(s->regs));
    REG(s, 0) = 3;
    REG(s, 0x20) = REG(s, 0x28) = UINT32_MAX;
    REG(s, 0x24) = REG(s, 0x2c) = 0xff;
    REG(s, 0x30) = REG(s, 0x34) = 0x00ff00ff;
    sent_kernel_reset(s);
}

static const MemoryRegionOps sent_ops = {
    .read = sent_read, .write = sent_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void sent_init(Object *obj)
{
    TC4xSentState *s = TC4X_SENT(obj);
    s->reset_due = -1;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sent_tick, s);
    s->fclock = qdev_init_clock_in(DEVICE(s), "fclock", sent_clock_changed,
                                   s, ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &sent_ops, s, TYPE_TC4X_SENT, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned i = 0; i < 10; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
}

static void sent_finalize(Object *obj)
{
    timer_free(TC4X_SENT(obj)->timer);
}

static int sent_post_load(void *opaque, int version_id)
{
    TC4xSentState *s = opaque;
    for (unsigned n = 0; n < 15; n++) {
        if (s->wdt_count[n] > CH(s, n, 0x34)) {
            return -EINVAL;
        }
    }
    sent_schedule(s);
    return 0;
}

static const VMStateDescription vmstate_sent = {
    .name = TYPE_TC4X_SENT, .version_id = 1, .minimum_version_id = 1,
    .post_load = sent_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fclock, TC4xSentState),
        VMSTATE_TIMER_PTR(timer, TC4xSentState),
        VMSTATE_UINT32_ARRAY(regs, TC4xSentState, 0x1000 / 4),
        VMSTATE_UINT32_ARRAY(wdt_count, TC4xSentState, 15),
        VMSTATE_UINT64_ARRAY(fraction, TC4xSentState, 16),
        VMSTATE_INT64(epoch, TC4xSentState),
        VMSTATE_INT64(reset_due, TC4xSentState),
        VMSTATE_END_OF_LIST()
    },
};

static void sent_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->vmsd = &vmstate_sent;
    device_class_set_legacy_reset(dc, sent_reset);
}

static const TypeInfo sent_info = {
    .name = TYPE_TC4X_SENT, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xSentState), .instance_init = sent_init,
    .instance_finalize = sent_finalize, .class_init = sent_class_init,
};

static void sent_register_types(void)
{
    type_register_static(&sent_info);
}
type_init(sent_register_types)
