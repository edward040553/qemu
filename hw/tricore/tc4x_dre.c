/*
 * TC4x Data Routing Engine configuration model.
 *
 * The TC4Z DRE window starts at 0xF9030000. Registers occupy the first
 * 0x8000 bytes and the embedded DRE SRAM occupies the second 0x8000 bytes.
 * Configuration accesses are backed by a migration-safe register file.
 * Data-plane routing is intentionally not fabricated here.
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/tricore/tc4x_dre.h"
#include "migration/vmstate.h"

#define DRE_CLC 0x0000
#define DRE_ID 0x0008

static uint64_t dre_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xDreState *s = opaque;
    uint64_t value = 0;

    for (unsigned i = 0; i < size; i++) {
        value |= (uint64_t)s->regs[offset + i] << (i * 8);
    }
    return value;
}

static void dre_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    TC4xDreState *s = opaque;

    if (offset == DRE_CLC && size == 4) {
        /*
         * DISS follows DISR. EDIS is stored for software readback. Other
         * reserved CLC bits read as zero.
         */
        memset(&s->regs[DRE_CLC], 0, 4);
        s->regs[DRE_CLC] = (value & 9) | ((value & 1) << 1);
        return;
    }

    for (unsigned i = 0; i < size; i++) {
        s->regs[offset + i] = value >> (i * 8);
    }
}

static const MemoryRegionOps dre_ops = {
    .read = dre_read,
    .write = dre_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = false,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = false,
    },
};

static void dre_reset(DeviceState *dev)
{
    TC4xDreState *s = TC4X_DRE(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[DRE_CLC] = 3;
    /*
     * The current MCAL does not gate initialization on DRE_ID. Keep the
     * unimplemented revision visible as zero instead of inventing silicon
     * identification values.
     */
    stl_le_p(&s->regs[DRE_ID], 0);
}

static void dre_realize(DeviceState *dev, Error **errp)
{
    TC4xDreState *s = TC4X_DRE(dev);

    memory_region_init_io(&s->mmio, OBJECT(s), &dre_ops, s,
                          TYPE_TC4X_DRE, TC4X_DRE_WINDOW_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static const VMStateDescription vmstate_dre = {
    .name = TYPE_TC4X_DRE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, TC4xDreState, TC4X_DRE_WINDOW_SIZE),
        VMSTATE_END_OF_LIST()
    },
};

static void dre_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = dre_realize;
    device_class_set_legacy_reset(dc, dre_reset);
    dc->vmsd = &vmstate_dre;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo dre_info = {
    .name = TYPE_TC4X_DRE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xDreState),
    .class_init = dre_class_init,
};

static void dre_register_types(void)
{
    type_register_static(&dre_info);
}

type_init(dre_register_types)
