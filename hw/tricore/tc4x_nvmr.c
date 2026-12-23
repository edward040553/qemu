/*
 * TC4Z PMUR/DMUR request/status windows, matching IfxPmur/IfxDmur SFRs.
 * DMUR EEPROM page writes follow the native INITWR/address/data/STWR sequence.
 * PMUR/UCB programming, margin reads, ECC and remapping are not implemented:
 * unsupported operations report OPER, never successful completion.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_nvmr.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define REQSTAT_BUSY (1U << 0)
#define REQSTAT_DONE (1U << 1)
#define REQSTAT_OPER (1U << 3)
#define REQSTAT_SLEEP (1U << 4)
#define REQSTAT_WR_ADDR_ER (1U << 8)
#define REQSTAT_WRITE_ERRORS ((7U << 8) | (0x1fU << 18))

static bool nvmr_write_address(TC4xNvmrState *s)
{
    /* Retain the full bus value to reject UCB and foreign-bank addresses. */
    return s->storage && !(s->address & 7) &&
           s->address + 8 <= memory_region_size(s->storage) &&
           (s->raw_address == s->address ||
            s->raw_address == s->storage_base + s->address);
}

static void nvmr_write_done(void *opaque)
{
    TC4xNvmrState *s = opaque;
    uint8_t *storage = memory_region_get_ram_ptr(s->storage);

    /* RRAM overwrites zero and one bits, without a NOR erase operation. */
    stl_le_p(storage + s->address, s->wdata[0]);
    stl_le_p(storage + s->address + 4, s->wdata[1]);
    memory_region_set_dirty(s->storage, s->address, 8);
    s->status = (s->status & ~REQSTAT_BUSY) | REQSTAT_DONE;
    s->initialized = false;
}

static void nvmr_request(TC4xNvmrState *s, uint32_t value)
{
    if (!value) {
        return;
    }
    if (s->status & REQSTAT_BUSY) {
        s->status |= REQSTAT_OPER;
        return;
    }
    if (value == 1) {
        memset(s->wdata, 0, sizeof(s->wdata));
        s->loaded_words = 0;
        s->initialized = true;
        s->status &= ~(REQSTAT_DONE | REQSTAT_WRITE_ERRORS);
        return;
    }
    if (value == 2 && s->data_memory && s->storage) {
        if (!nvmr_write_address(s)) {
            s->status |= REQSTAT_WR_ADDR_ER | REQSTAT_OPER;
        } else if (!s->initialized || s->loaded_words != 3 ||
                   (s->status & REQSTAT_SLEEP)) {
            /* Detailed WDATER/WDATSTAT encodings require the RRAM manual. */
            s->status |= REQSTAT_OPER;
        } else {
            s->status = (s->status & ~REQSTAT_DONE) | REQSTAT_BUSY;
            /* Functional completion delay, not a silicon programming time. */
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5000);
        }
        return;
    }
    s->status = (s->status & ~REQSTAT_DONE) | REQSTAT_OPER;
    qemu_log_mask(LOG_UNIMP, "tc4x-nvmr: request 0x%x not implemented\n",
                  value);
}

static void nvmr_trace(TC4xNvmrState *s, const char *what, hwaddr offset,
                        uint64_t value)
{
    static unsigned logged;

    if (!qemu_loglevel_mask(LOG_UNIMP) || logged > 300) {
        return;
    }
    logged++;
    {
        g_autofree char *path = object_get_canonical_path(OBJECT(s));

        qemu_log_mask(LOG_UNIMP, "tc4x-nvmr[%s]: %s off=0x%x value=0x%x",
                      path, what, (unsigned)offset, (unsigned)value);
    }
}

static uint64_t nvmr_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xNvmrState *s = opaque;
    unsigned words = s->data_memory ? 2 : 8;

    nvmr_trace(s, "read", offset, 0);

    if (offset >= 0x40 && offset < 0x40 + words * 4) {
        return s->wdata[(offset - 0x40) / 4];
    }
    switch (offset) {
    case 0: case 4: return s->config[offset / 4];
    case 8: return s->wait_cycles;
    case 0x38: return 0; /* No ECC injection yet. */
    case 0x3c: return s->address;
    case 0x60: return 0; /* ACCFLAG decoding remains unimplemented. */
    case 0x74: case 0x7c: return 0; /* Write-only command registers. */
    case 0x78: return s->status;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-nvmr: read offset 0x%" HWADDR_PRIx
                      " not implemented\n", offset);
        return 0;
    }
}

static void nvmr_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    TC4xNvmrState *s = opaque;
    unsigned words = s->data_memory ? 2 : 8;

    nvmr_trace(s, "write", offset, value);

    if ((s->status & REQSTAT_BUSY) &&
        (offset == 0x3c || (offset >= 0x40 && offset < 0x60))) {
        s->status |= REQSTAT_OPER;
        return;
    }
    if (offset >= 0x40 && offset < 0x40 + words * 4) {
        s->wdata[(offset - 0x40) / 4] = value;
        s->loaded_words |= 1U << ((offset - 0x40) / 4);
        return;
    }
    switch (offset) {
    case 0:
        s->config[0] = value & (s->data_memory ? 0xf0000000 : 0x00010500);
        break;
    case 4:
        /* NVMCON3 contains ECC test controls; do not pretend to inject. */
        goto unimplemented;
    case 8:
        s->wait_cycles = value & 0x1f;
        break;
    case 0x3c:
        s->address = value & (s->data_memory ? 0xfffff : 0x3fffff);
        s->raw_address = value;
        break;
    case 0x38: case 0x60: case 0x78:
        break; /* Read-only status. */
    case 0x74:
        nvmr_request(s, value);
        break;
    case 0x7c:
        /* CLRSTAT strobes are not in the same positions as REQSTAT flags. */
        if (value & (1U << 0)) {
            s->status &= ~(1U << 2);
        }
        if (value & (1U << 1)) {
            s->status &= ~(1U << 3);
        }
        if (value & (1U << 2)) {
            s->status &= ~(1U << 11);
        }
        if (value & (1U << 3)) {
            s->status &= ~(3U << 12);
        }
        if (value & (1U << 4)) {
            s->status &= ~(3U << 14);
        }
        if (value & (1U << 5)) {
            s->status &= ~(1U << 7);
        }
        if (value & (1U << 6)) {
            s->status &= ~(1U << 6);
        }
        if (value & (1U << 7)) {
            s->status &= ~(1U << 16);
        }
        if (value & (1U << 9)) {
            s->status &= ~REQSTAT_DONE;
        }
        if (value & (1U << 10)) {
            s->status &= ~(1U << 5);
        }
        break;
    default:
    unimplemented:
        qemu_log_mask(LOG_UNIMP, "tc4x-nvmr: write offset 0x%" HWADDR_PRIx
                      " value 0x%" PRIx64 " not implemented\n", offset, value);
    }
}

static const MemoryRegionOps nvmr_ops = {
    .read = nvmr_read,
    .write = nvmr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void nvmr_reset(DeviceState *dev)
{
    TC4xNvmrState *s = TC4X_NVMR(dev);
    memset(s->config, 0, sizeof(s->config));
    memset(s->wdata, 0, sizeof(s->wdata));
    s->wait_cycles = s->address = s->status = 0;
    s->raw_address = 0;
    s->loaded_words = 0;
    s->initialized = false;
    timer_del(s->timer);
}

static void nvmr_init(Object *obj)
{
    TC4xNvmrState *s = TC4X_NVMR(obj);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, nvmr_write_done, s);
    memory_region_init_io(&s->mmio, obj, &nvmr_ops, s, TYPE_TC4X_NVMR, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static void nvmr_finalize(Object *obj)
{
    timer_free(TC4X_NVMR(obj)->timer);
}

static int nvmr_post_load(void *opaque, int version_id)
{
    TC4xNvmrState *s = opaque;
    if (timer_pending(s->timer) &&
        (!(s->status & REQSTAT_BUSY) || !s->data_memory ||
         !s->initialized || s->loaded_words != 3 || !nvmr_write_address(s))) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_nvmr = {
    .name = TYPE_TC4X_NVMR,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = nvmr_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(config, TC4xNvmrState, 2),
        VMSTATE_UINT32(wait_cycles, TC4xNvmrState),
        VMSTATE_UINT32(address, TC4xNvmrState),
        VMSTATE_UINT32_ARRAY(wdata, TC4xNvmrState, 8),
        VMSTATE_UINT32(status, TC4xNvmrState),
        VMSTATE_UINT32(raw_address, TC4xNvmrState),
        VMSTATE_UINT8(loaded_words, TC4xNvmrState),
        VMSTATE_BOOL(initialized, TC4xNvmrState),
        VMSTATE_TIMER_PTR(timer, TC4xNvmrState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property nvmr_properties[] = {
    DEFINE_PROP_BOOL("data-memory", TC4xNvmrState, data_memory, false),
    DEFINE_PROP_UINT32("storage-base", TC4xNvmrState, storage_base, 0),
    DEFINE_PROP_LINK("storage", TC4xNvmrState, storage,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static void nvmr_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_legacy_reset(dc, nvmr_reset);
    device_class_set_props(dc, nvmr_properties);
    dc->vmsd = &vmstate_nvmr;
}

static const TypeInfo nvmr_info = {
    .name = TYPE_TC4X_NVMR,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xNvmrState),
    .instance_init = nvmr_init,
    .instance_finalize = nvmr_finalize,
    .class_init = nvmr_class_init,
};

static void nvmr_register_types(void)
{
    type_register_static(&nvmr_info);
}
type_init(nvmr_register_types)
