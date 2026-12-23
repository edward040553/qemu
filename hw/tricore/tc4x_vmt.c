/*
 * TC4x volatile memory test control: nominal LMU clear and single read.
 * SFR contracts: IfxVmt_regdef.h; shell IDs: IfxVmt_cfg_TC4Zx.h and
 * IfxVmt_cfg_TC49xN.h; LMU geometry is variant specific. The SoC selects the
 * shell numbering through the tc49-shells property.
 * March tests, ECC generation/injection, secure shells, other memories and
 * access protection are absent. Unsupported tests never set successful DONE.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_vmt.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "system/address-spaces.h"

static int vmt_lmu(TC4xVmtState *s, unsigned shell)
{
    if (s->tc49_shells) {
        /* TC49xN: LMU0..2 on VMT0 shells 19..21, LMU3..5 on VMT1 shells 0..2. */
        if (s->instance == 0 && shell >= 19 && shell <= 21) {
            return shell - 19;
        }
        if (s->instance == 1 && shell <= 2) {
            return shell + 3;
        }
        return -1;
    }
    if (s->instance == 0 && shell >= 19 && shell <= 20) {
        return shell - 19;
    }
    if (s->instance == 1 && shell >= 12 && shell <= 13) {
        return shell - 10;
    }
    if (s->instance == 3 && shell >= 12 && shell <= 13) {
        return shell - 8;
    }
    return -1;
}

static void vmt_schedule(TC4xVmtState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t next = INT64_MAX;
    bool enabled = !(s->clc & 2) && clock_get(s->fclock);

    for (unsigned i = 0; i < 32; i++) {
        if (enabled && (s->pending & (1U << i))) {
            if (s->due[i] < 0) {
                /* Functional latency: 16 bytes per cycle for a clear. */
                unsigned ticks = s->operation[i] == 1 ? 32768 : 4;
                s->due[i] = now + MAX(1, clock_ticks_to_ns(s->fclock, ticks));
            }
            next = MIN(next, s->due[i]);
        } else {
            s->due[i] = -1;
        }
    }
    if (next == INT64_MAX) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, next);
    }
}

static void vmt_complete(void *opaque)
{
    TC4xVmtState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned i = 0; i < 32; i++) {
        if (s->due[i] >= 0 && s->due[i] <= now) {
            int bank = vmt_lmu(s, i);
            MemTxResult result = MEMTX_ERROR;

            s->pending &= ~(1U << i);
            s->due[i] = -1;
            if (bank >= 0 && s->lmu_ram) {
                hwaddr offset = bank * 512 * KiB;
                if (s->operation[i] == 1) {
                    g_autofree uint8_t *zeros = g_malloc0(512 * KiB);
                    address_space_write(s->lmu_as, offset,
                                        MEMTXATTRS_UNSPECIFIED, zeros, 512 * KiB);
                }
                /* Single read completes on the internal port; encoded ECC
                 * RDBFL readout remains unimplemented, as before. */
                result = MEMTX_OK;
            } else if (bank >= 0) {
                hwaddr base = 0xB0400000ULL + bank * 512 * KiB;
                if (s->operation[i] == 1) {
                    g_autofree uint8_t *zeros = g_malloc0(512 * KiB);
                    result = address_space_write(&address_space_memory, base,
                                                 MEMTXATTRS_UNSPECIFIED,
                                                 zeros, 512 * KiB);
                } else {
                    uint8_t data[16];
                    result = address_space_read(&address_space_memory,
                                                base + s->range[i] * 16,
                                                MEMTXATTRS_UNSPECIFIED,
                                                data, sizeof(data));
                    /* ECC-encoded RDBFL readout is not implemented yet. */
                }
            }
            s->status[i] = result == MEMTX_OK ? 1 : 2;
            if (result == MEMTX_OK) {
                s->done |= 1U << i;
            }
        }
    }
    vmt_schedule(s);
}

static void vmt_start(TC4xVmtState *s, unsigned i)
{
    uint32_t control = s->control[i] & ~1U;
    uint32_t bit = 1U << i;

    s->done &= ~bit;
    s->status[i] = 0;
    if (!(s->memtest & bit) || vmt_lmu(s, i) < 0) {
        goto unsupported;
    }
    if (control == 0x8000) {
        s->operation[i] = 1;
    } else if (control == 8 && s->config0[i] == 0x1001 &&
               !s->config1[i] && !(s->range[i] & 0x8000)) {
        s->operation[i] = 2;
    } else {
        goto unsupported;
    }
    s->pending |= bit;
    s->due[i] = -1;
    vmt_schedule(s);
    return;
unsupported:
    s->status[i] = 2;
    qemu_log_mask(LOG_UNIMP, "tc4x-vmt%u: shell %u test 0x%x unsupported\n",
                  s->instance, i, s->control[i]);
}

static uint32_t vmt_read_reg(TC4xVmtState *s, hwaddr offset)
{
    if (offset >= 0x40 && offset < 0x80 && (offset & 0x1f) < 0x18) {
        return s->accen[(offset - 0x40) / 4];
    }
    if (offset >= 0x1000 && offset < 0x5000) {
        unsigned i = (offset - 0x1000) / 0x200;
        switch (offset & 0x1ff) {
        case 0: return s->config0[i];
        case 4: return s->config1[i];
        case 0xc: return s->control[i];
        case 0x10: return s->status[i];
        case 0x14: return s->range[i];
        case 0x1d0: return s->alarm[i];
        }
    }
    switch (offset) {
    case 0: return s->clc;
    case 0x20: return s->prot[0];
    case 0x24: return s->prot[1];
    case 0x2c: return s->prot[2];
    case 0x80: return s->memtest;
    case 0x84: return s->memmap;
    case 0x88: return 0; /* LMU is not an auto-initialized cache shell. */
    case 0x8c: return s->done;
    case 0x90: case 0xa4: case 0xa8: case 0xac: return 0;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-vmt%u: read offset 0x%"
                      HWADDR_PRIx " not implemented\n", s->instance, offset);
        return 0;
    }
}

static uint64_t vmt_read(void *opaque, hwaddr offset, unsigned size)
{
    return vmt_read_reg(opaque, offset & ~3ULL) >> ((offset & 3) * 8);
}

static void vmt_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    TC4xVmtState *s = opaque;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;
    uint32_t *reg = NULL, mask = 0;

    value <<= shift;
    offset &= ~3ULL;
    if (offset >= 0x40 && offset < 0x80 && (offset & 0x1f) < 0x18) {
        static const uint32_t masks[] = {
            UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
        };
        reg = &s->accen[(offset - 0x40) / 4];
        mask = masks[(offset & 0x1f) / 4];
    } else if (offset >= 0x1000 && offset < 0x5000) {
        unsigned i = (offset - 0x1000) / 0x200;
        if ((s->pending & (1U << i)) && (offset & 0x1ff) != 0xc) {
            return; /* Keep the active operation's configuration stable. */
        }
        switch (offset & 0x1ff) {
        case 0:
            reg = &s->config0[i];
            mask = 0xf0ff;
            break;
        case 4:
            reg = &s->config1[i];
            mask = 0xffff;
            break;
        case 0xc: {
            uint32_t old = s->control[i];
            s->control[i] = ((old & ~lanes) | value) & 0x8aff;
            if ((s->control[i] & ~old & 1) && !(s->pending & (1U << i))) {
                vmt_start(s, i);
            }
            return;
        }
        case 0x10:
            return;
        case 0x14:
            reg = &s->range[i];
            mask = 0xffff;
            break;
        case 0x1d0:
            reg = &s->alarm[i];
            mask = 0x37;
            break;
        }
    } else {
        switch (offset) {
        case 0:
            value = (s->clc & ~lanes) | value;
            s->clc = (value & 9) | ((value & 1) << 1);
            vmt_schedule(s);
            return;
        case 0x20: case 0x24: case 0x2c:
            reg = &s->prot[offset == 0x20 ? 0 : offset == 0x24 ? 1 : 2];
            mask = (value & 8 ? 7 : 0) |
                   (value & (1U << 31) ? 0x7fff0000 : 0);
            break;
        case 0x80:
            s->memtest = (s->memtest & ~lanes) | value;
            s->pending &= s->memtest;
            vmt_schedule(s);
            return;
        case 0x84:
            reg = &s->memmap;
            mask = UINT32_MAX;
            break;
        case 0x88: case 0x8c: case 0x90: case 0xa4: case 0xa8: case 0xac:
            return;
        }
    }
    if (reg) {
        mask &= lanes;
        *reg = (*reg & ~mask) | (value & mask);
    } else {
        qemu_log_mask(LOG_UNIMP, "tc4x-vmt%u: write offset 0x%"
                      HWADDR_PRIx " not implemented\n", s->instance, offset);
    }
}

static void vmt_clock_changed(void *opaque, ClockEvent event)
{
    TC4xVmtState *s = opaque;
    for (unsigned i = 0; i < 32; i++) {
        s->due[i] = -1;
    }
    vmt_schedule(s);
}

static void vmt_reset(DeviceState *dev)
{
    TC4xVmtState *s = TC4X_VMT(dev);
    timer_del(s->timer);
    s->clc = 3;
    s->memtest = s->memmap = s->done = s->pending = 0;
    memset(s->prot, 0, sizeof(s->prot));
    memset(s->accen, 0, sizeof(s->accen));
    memset(s->config0, 0, sizeof(s->config0));
    memset(s->config1, 0, sizeof(s->config1));
    memset(s->control, 0, sizeof(s->control));
    memset(s->range, 0, sizeof(s->range));
    memset(s->status, 0, sizeof(s->status));
    memset(s->alarm, 0, sizeof(s->alarm));
    memset(s->operation, 0, sizeof(s->operation));
    for (unsigned i = 0; i < 32; i++) {
        s->due[i] = -1;
    }
}

static const MemoryRegionOps vmt_ops = {
    .read = vmt_read, .write = vmt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void vmt_init(Object *obj)
{
    TC4xVmtState *s = TC4X_VMT(obj);
    s->clc = 3;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vmt_complete, s);
    s->fclock = qdev_init_clock_in(DEVICE(s), "fclock", vmt_clock_changed,
                                   s, ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &vmt_ops, s, TYPE_TC4X_VMT, 0x20000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static void vmt_finalize(Object *obj)
{
    timer_free(TC4X_VMT(obj)->timer);
}

static const VMStateDescription vmstate_vmt = {
    .name = TYPE_TC4X_VMT, .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fclock, TC4xVmtState),
        VMSTATE_TIMER_PTR(timer, TC4xVmtState),
        VMSTATE_UINT32(clc, TC4xVmtState),
        VMSTATE_UINT32_ARRAY(prot, TC4xVmtState, 3),
        VMSTATE_UINT32_ARRAY(accen, TC4xVmtState, 16),
        VMSTATE_UINT32(memtest, TC4xVmtState),
        VMSTATE_UINT32(memmap, TC4xVmtState),
        VMSTATE_UINT32(done, TC4xVmtState),
        VMSTATE_UINT32(pending, TC4xVmtState),
        VMSTATE_UINT32_ARRAY(config0, TC4xVmtState, 32),
        VMSTATE_UINT32_ARRAY(config1, TC4xVmtState, 32),
        VMSTATE_UINT32_ARRAY(control, TC4xVmtState, 32),
        VMSTATE_UINT32_ARRAY(range, TC4xVmtState, 32),
        VMSTATE_UINT32_ARRAY(status, TC4xVmtState, 32),
        VMSTATE_UINT32_ARRAY(alarm, TC4xVmtState, 32),
        VMSTATE_UINT8_ARRAY(operation, TC4xVmtState, 32),
        VMSTATE_INT64_ARRAY(due, TC4xVmtState, 32),
        VMSTATE_END_OF_LIST()
    },
};

static const Property vmt_properties[] = {
    DEFINE_PROP_UINT8("instance", TC4xVmtState, instance, 0),
    DEFINE_PROP_BOOL("tc49-shells", TC4xVmtState, tc49_shells, false),
};

static void vmt_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_props(dc, vmt_properties);
    device_class_set_legacy_reset(dc, vmt_reset);
    dc->vmsd = &vmstate_vmt;
}

static const TypeInfo vmt_info = {
    .name = TYPE_TC4X_VMT, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xVmtState), .instance_init = vmt_init,
    .instance_finalize = vmt_finalize, .class_init = vmt_class_init,
};

static void vmt_register_types(void)
{
    type_register_static(&vmt_info);
}
type_init(vmt_register_types)
