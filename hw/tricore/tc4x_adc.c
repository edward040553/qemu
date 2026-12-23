/*
 * TC4x ADC clock/APU window and TMADC control/state machines
 * (TC4Zx five instances, TC49xN seven).
 * Conversion engines, APU resets and access enforcement are not implemented.
 * Power-up/calibration timing uses functional SPB-clock intervals, not the
 * analog converter clock or silicon calibration algorithms.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_adc.h"
#include "hw/core/qdev-clock.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define TM(s, n, off) ((s)->tmadc[(n) * (0x800 / 4) + (off) / 4])

static const unsigned adc_phase_ticks[] = { 0, 8, 100, 10000 };

static void adc_schedule(TC4xAdcState *s)
{
    int64_t next = INT64_MAX;
    bool enabled = !(s->clc & 2) && clock_get(s->fclock);
    for (unsigned n = 0; n < TC4X_ADC_TMADC_COUNT; n++) {
        if (!enabled || !s->phase[n]) {
            s->due[n] = -1;
        } else {
            if (s->due[n] < 0) {
                s->due[n] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                    MAX(1, clock_ticks_to_ns(s->fclock,
                                             adc_phase_ticks[s->phase[n]]));
            }
            next = MIN(next, s->due[n]);
        }
    }
    if (next == INT64_MAX) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, next);
    }
}

/* MMIO may execute before the main loop dispatches an expired timer. Commit
 * those transitions before interpreting RUN/SUCAL, otherwise a command sent
 * after DISABLE -> CONFIG can be silently discarded as if still disabled.
 * Consecutive phases keep their planned deadlines, not callback latency. */
static bool adc_sync(TC4xAdcState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool changed = false;

    if ((s->clc & 2) || !clock_is_enabled(s->fclock)) {
        return false;
    }
    for (unsigned n = 0; n < TC4X_ADC_TMADC_COUNT; n++) {
        while (s->due[n] >= 0 && s->due[n] <= now) {
            int64_t deadline = s->due[n];

            changed = true;
            s->due[n] = -1;
            switch (s->phase[n]) {
            case 1: /* DISABLE -> CONFIG */
                TM(s, n, 0x1d4) = 0;
                s->phase[n] = 0;
                break;
            case 2: /* POWER-UP -> SUCAL or READY */
                TM(s, n, 0x1d4) = 0x22 | (s->calibrate[n] ? 4 : 0);
                s->phase[n] = s->calibrate[n] ? 3 : 0;
                break;
            case 3: /* SUCAL -> READY */
                TM(s, n, 0x1d4) = 0x2a;
                s->phase[n] = 0;
                s->calibrate[n] = false;
                break;
            }
            if (s->phase[n]) {
                s->due[n] = deadline + MAX(1, clock_ticks_to_ns(s->fclock,
                                              adc_phase_ticks[s->phase[n]]));
            }
        }
    }
    return changed;
}

static void adc_tick(void *opaque)
{
    TC4xAdcState *s = opaque;

    adc_sync(s);
    adc_schedule(s);
}

static void adc_before_mmio(TC4xAdcState *s)
{
    if (adc_sync(s)) {
        adc_schedule(s);
    }
}

static void adc_clock_enable(TC4xAdcState *s, uint32_t value)
{
    uint32_t old = s->clken;
    s->clken = value & 0x1f;
    for (unsigned n = 0; n < TC4X_ADC_TMADC_COUNT; n++) {
        if (!(s->clken & (1U << n))) {
            s->phase[n] = 0;
            s->due[n] = -1;
            s->calibrate[n] = false;
            TM(s, n, 0) &= ~2U;
            TM(s, n, 0x1d4) = 1;
        } else if (!(old & (1U << n))) {
            s->phase[n] = 1;
            s->due[n] = -1;
        }
    }
    adc_schedule(s);
}

static uint32_t tmadc_mask(hwaddr off)
{
    if (off >= 0x18 && off < 0xd8) {
        switch ((off - 0x18) % 12) {
        case 0: return UINT32_MAX; /* STC */
        case 4: return 0x01ffffff; /* CH.CFG */
        case 8: return 0; /* CH.STAT */
        }
    }
    if (off >= 0x10c && off <= 0x184 && (off & 7) == 4) {
        return 0x3f;
    }
    if (off >= 0x1b0 && off < 0x1cc) {
        return 0x3fffff;
    }
    switch (off) {
    case 0: return 0xe0c; /* RUN/SUCAL are commands. */
    case 4: return 0x1f0f;
    case 0xc: case 0x190: case 0x194: case 0x198: case 0x1d4:
        return 0;
    case 0x10: return 0xffff;
    case 0xd8: case 0xdc: return 0xffff000f;
    case 0x188: case 0x18c: return 0x1f;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-tmadc: register 0x%" HWADDR_PRIx
                      " not implemented\n", off);
        return 0;
    }
}

static uint64_t tmadc_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xAdcState *s = opaque;
    unsigned n = offset / 0x800;
    hwaddr off = offset & 0x7fc;

    adc_before_mmio(s);
    tmadc_mask(off);
    return TM(s, n, off) >> ((offset & 3) * 8);
}

static void tmadc_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    TC4xAdcState *s = opaque;
    unsigned n = offset / 0x800;
    hwaddr off = offset & 0x7fc;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;
    uint32_t mask = tmadc_mask(off) & lanes;

    adc_before_mmio(s);
    value <<= shift;
    TM(s, n, off) = (TM(s, n, off) & ~mask) | (value & mask);
    if (off == 0 && (s->clken & (1U << n)) &&
        !(TM(s, n, 0x1d4) & 3)) {
        if (value & 1) {
            s->calibrate[n] = true;
        }
        if (value & 2) {
            TM(s, n, 0) |= 2;
            TM(s, n, 0x1d4) = 0x12;
            s->phase[n] = 2;
            s->due[n] = -1;
            adc_schedule(s);
        }
    } else if (off == 0xc && (value & 0x3ffff)) {
        /* No conversion result is fabricated for an unmodeled analog input. */
        qemu_log_mask(LOG_UNIMP,
                      "tc4x-tmadc: software conversion not implemented\n");
    }
}

static const MemoryRegionOps tmadc_ops = {
    .read = tmadc_read, .write = tmadc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint32_t *adc_prot(TC4xAdcState *s, hwaddr offset)
{
    if (offset == 0xc) {
        return &s->protse;
    }
    if (offset >= 0x80 && offset < 0xc0) {
        return &s->prote[(offset - 0x80) / 4];
    }
    return NULL;
}

static uint64_t adc_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xAdcState *s = opaque;
    uint32_t *prot = adc_prot(s, offset);

    adc_before_mmio(s);
    if (offset == 0) {
        return s->clc;
    }
    if (prot) {
        return *prot;
    }
    if (offset >= 0xc0 && offset < 0x2c0) {
        return s->accen[(offset - 0xc0) / 4];
    }
    switch (offset) {
    case 0x890: return s->clken;
    case 0x89c: return s->cdsp_clken;
    case 0x8a0: return s->supply;
    case 0x8a4: return s->tmsmod;
    }
    qemu_log_mask(LOG_UNIMP, "tc4x-adc: read offset 0x%" HWADDR_PRIx
                  " not implemented\n", offset);
    return 0;
}

static void adc_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    TC4xAdcState *s = opaque;
    uint32_t *prot = adc_prot(s, offset);

    adc_before_mmio(s);
    if (offset == 0) {
        s->clc = (value & 9) | ((value & 1) << 1);
        adc_schedule(s);
        return;
    }
    if (prot) {
        if (value & (1U << 3)) {
            *prot = (*prot & ~7U) | (value & 7);
        }
        if (value & (1U << 31)) {
            *prot = (*prot & 7) | (value & 0x7fff0000);
        }
        return;
    }
    if (offset >= 0xc0 && offset < 0x2c0) {
        static const uint32_t masks[8] = {
            UINT32_MAX, 0xff, UINT32_MAX, 0xff,
            0x00ff00ff, 0x00ff00ff, 0, 0,
        };
        unsigned index = (offset - 0xc0) / 4;
        s->accen[index] = value & masks[index % 8];
        return;
    }
    switch (offset) {
    case 0x890:
        adc_clock_enable(s, value);
        return;
    case 0x89c:
        s->cdsp_clken = value & 0x80000003;
        return;
    case 0x8a0:
        s->supply = value & 0x8013;
        return;
    case 0x8a4:
        s->tmsmod = value & 7;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "tc4x-adc: write offset 0x%" HWADDR_PRIx
                  " value 0x%" PRIx64 " not implemented\n", offset, value);
}

static const MemoryRegionOps adc_ops = {
    .read = adc_read,
    .write = adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void adc_reset(DeviceState *dev)
{
    TC4xAdcState *s = TC4X_ADC(dev);
    s->clc = 3;
    s->protse = 0;
    memset(s->prote, 0, sizeof(s->prote));
    memset(s->accen, 0, sizeof(s->accen));
    memset(s->tmadc, 0, sizeof(s->tmadc));
    memset(s->phase, 0, sizeof(s->phase));
    memset(s->calibrate, 0, sizeof(s->calibrate));
    s->clken = s->cdsp_clken = s->supply = s->tmsmod = 0;
    for (unsigned n = 0; n < TC4X_ADC_TMADC_COUNT; n++) {
        s->due[n] = -1;
        TM(s, n, 0x1d4) = 1;
    }
    timer_del(s->timer);
}

static void adc_clock_changed(void *opaque, ClockEvent event)
{
    TC4xAdcState *s = opaque;

    if (event == ClockPreUpdate) {
        adc_sync(s);
        return;
    }
    for (unsigned n = 0; n < TC4X_ADC_TMADC_COUNT; n++) {
        s->due[n] = -1;
    }
    adc_schedule(s);
}

static void adc_init(Object *obj)
{
    TC4xAdcState *s = TC4X_ADC(obj);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, adc_tick, s);
    s->fclock = qdev_init_clock_in(DEVICE(s), "fclock", adc_clock_changed,
                                   s, ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &adc_ops, s, TYPE_TC4X_ADC, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    memory_region_init_io(&s->tmadc_mmio, obj, &tmadc_ops, s,
                          "tc4x-tmadc", TC4X_ADC_TMADC_COUNT * 0x800);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->tmadc_mmio);
}

static void adc_finalize(Object *obj)
{
    timer_free(TC4X_ADC(obj)->timer);
}

static int adc_post_load(void *opaque, int version_id)
{
    TC4xAdcState *s = opaque;
    for (unsigned n = 0; n < TC4X_ADC_TMADC_COUNT; n++) {
        if (s->phase[n] > 3) {
            return -EINVAL;
        }
    }
    adc_schedule(s);
    return 0;
}

/* Preserve the five-instance TC4Z migration stream. */
static int adc_pre_load(void *opaque)
{
    TC4xAdcState *s = opaque;

    for (unsigned n = 5; n < TC4X_ADC_TMADC_COUNT; n++) {
        memset(&TM(s, n, 0), 0, 0x800);
        TM(s, n, 0x1d4) = 1;
        s->phase[n] = 0;
        s->calibrate[n] = false;
        s->due[n] = -1;
    }
    return 0;
}

static bool adc_extra_needed(void *opaque)
{
    TC4xAdcState *s = opaque;

    for (unsigned n = 5; n < TC4X_ADC_TMADC_COUNT; n++) {
        if (s->phase[n] || s->calibrate[n] || s->due[n] != -1) {
            return true;
        }
        for (unsigned off = 0; off < 0x800; off += 4) {
            if (TM(s, n, off) != (off == 0x1d4 ? 1 : 0)) {
                return true;
            }
        }
    }
    return false;
}

static const VMStateDescription vmstate_adc_extra = {
    .name = TYPE_TC4X_ADC "/extra-tmadc",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = adc_extra_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_SUB_ARRAY(tmadc, TC4xAdcState, 5 * 0x800 / 4,
                                (TC4X_ADC_TMADC_COUNT - 5) * 0x800 / 4),
        VMSTATE_UINT8_SUB_ARRAY(phase, TC4xAdcState, 5,
                               TC4X_ADC_TMADC_COUNT - 5),
        VMSTATE_BOOL_SUB_ARRAY(calibrate, TC4xAdcState, 5,
                              TC4X_ADC_TMADC_COUNT - 5),
        VMSTATE_SUB_ARRAY(due, TC4xAdcState, 5, TC4X_ADC_TMADC_COUNT - 5,
                         0, vmstate_info_int64, int64_t),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_adc = {
    .name = TYPE_TC4X_ADC,
    .version_id = 2,
    .minimum_version_id = 2,
    .pre_load = adc_pre_load,
    .post_load = adc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(clc, TC4xAdcState),
        VMSTATE_UINT32(protse, TC4xAdcState),
        VMSTATE_UINT32_ARRAY(prote, TC4xAdcState, 16),
        VMSTATE_UINT32_ARRAY(accen, TC4xAdcState, 128),
        VMSTATE_CLOCK(fclock, TC4xAdcState),
        VMSTATE_TIMER_PTR(timer, TC4xAdcState),
        VMSTATE_UINT32(clken, TC4xAdcState),
        VMSTATE_UINT32(cdsp_clken, TC4xAdcState),
        VMSTATE_UINT32(supply, TC4xAdcState),
        VMSTATE_UINT32(tmsmod, TC4xAdcState),
        VMSTATE_UINT32_SUB_ARRAY(tmadc, TC4xAdcState, 0, 5 * 0x800 / 4),
        VMSTATE_UINT8_SUB_ARRAY(phase, TC4xAdcState, 0, 5),
        VMSTATE_BOOL_SUB_ARRAY(calibrate, TC4xAdcState, 0, 5),
        VMSTATE_SUB_ARRAY(due, TC4xAdcState, 0, 5,
                         0, vmstate_info_int64, int64_t),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_adc_extra,
        NULL
    },
};

static void adc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_legacy_reset(dc, adc_reset);
    dc->vmsd = &vmstate_adc;
}

static const TypeInfo adc_info = {
    .name = TYPE_TC4X_ADC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xAdcState),
    .instance_init = adc_init,
    .instance_finalize = adc_finalize,
    .class_init = adc_class_init,
};

static void adc_register_types(void)
{
    type_register_static(&adc_info);
}
type_init(adc_register_types)
