/*
 * TC4x LMU configuration protection (TC4Dx UM ch. 3 and 10, TC4Z SFRs).
 * LMU SRAM SRI access protection; ECC/EDC injection is not modeled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "hw/core/irq.h"
#include "hw/tricore/tc4x_lmu.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"

static const uint32_t lmu_masks[8] = {
    UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
    0x00ff00ff, 0x00ff00ff, 0xdfffffc0, 0xdfffffc0,
};

static const uint32_t lmu_defaults[8] = {
    0x10000003, 0, UINT32_MAX, UINT32_MAX,
    0x00ff00ff, 0x00ff00ff, 0, 0xdfffffc0,
};

static bool lmu_region_window(hwaddr offset)
{
    return (offset >= 0x80 && offset < 0x280) ||
           (offset >= 0x300 && offset < 0x320);
}

static bool lmu_valid_access(void *opaque, hwaddr offset, unsigned size,
                             bool write, MemTxAttrs attrs)
{
    if ((size != 4 && size != 8) || (offset & (size - 1))) {
        return false;
    }
    if (lmu_region_window(offset)) {
        return true;
    }
    return size == 4 && (offset == 8 || offset == 0x28 ||
                        offset == 0x60 || offset == 0x64 || offset == 0x70);
}

static uint32_t lmu_read_word(TC4xLmuConfigState *s, hwaddr offset)
{
    if (offset >= 0x80 && offset < 0x280) {
        return s->regions[(offset - 0x80) / 4];
    }
    if (offset >= 0x300 && offset < 0x320) {
        unsigned state = s->protrgn & 7;
        unsigned word = (offset - 0x300) / 4;

        if (state >= 1 && state <= 3) {
            return s->shadow[word];
        }
        return s->regions[((s->protrgn >> 8) & 15) * 8 + word];
    }
    switch (offset) {
    case 8: return 0x0088c005;
    case 0x28: return s->protse;
    case 0x60: return s->memcon;
    case 0x64: return s->sctrl;
    case 0x70: return s->protrgn;
    default: g_assert_not_reached();
    }
}

static MemTxResult lmu_read(void *opaque, hwaddr offset, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    TC4xLmuConfigState *s = opaque;

    *value = lmu_read_word(s, offset);
    if (size == 8) {
        *value |= (uint64_t)lmu_read_word(s, offset + 4) << 32;
    }
    return MEMTX_OK;
}

static void lmu_prot_write(TC4xLmuConfigState *s, uint32_t *prot,
                           uint32_t value, MemTxAttrs attrs, bool selector)
{
    uint32_t old = *prot;
    uint32_t next = old;
    unsigned old_state = old & 7;

    if (!tricore_prot_write(&next, value, attrs)) {
        qemu_irq_pulse(s->apu_alarm);
        return;
    }
    if (selector) {
        /* SEL uses the owner before this transaction, even when OWEN changes
         * that owner. A locked write ignores SEL unless it unlocks PROT. */
        bool owner = tricore_prot_unlocked(old & ~7u, attrs);
        bool writable = old_state <= 2 || (next & 7) <= 2;

        next = (next & ~0xf00u) |
               (owner && writable ? value & 0xf00u : old & 0xf00u);
        if ((old_state == 1 && (next & 7) == 4) ||
            (old_state == 3 && (next & 7) == 5)) {
            memcpy(&s->regions[((next >> 8) & 15) * 8], s->shadow,
                   sizeof(s->shadow));
            tricore_sri_tlb_flush();
        }
    }
    *prot = next;
}

static void lmu_write_word(TC4xLmuConfigState *s, hwaddr offset, uint32_t value)
{
    if (offset >= 0x300 && offset < 0x320) {
        unsigned word = (offset - 0x300) / 4;

        s->shadow[word] = value & lmu_masks[word];
        if (!(s->protrgn & 7)) {
            s->regions[((s->protrgn >> 8) & 15) * 8 + word] = s->shadow[word];
            tricore_sri_tlb_flush();
        }
        return;
    }
    if (offset == 0x60) {
        /* Error status is W0C. ERRDISWE is a strobe, never retained. */
        s->memcon &= value | ~0xd4u;
        if (value & 0x100) {
            s->memcon = (s->memcon & ~0x200u) | (value & 0x200);
        }
        return;
    }
    /* EDC injection and comparator tests require the SRAM safety datapath. */
    qemu_log_mask(LOG_UNIMP, "tc4x-lmu-config: safety injection value 0x%x "
                  "not implemented\n", value);
}

static MemTxResult lmu_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    TC4xLmuConfigState *s = opaque;
    uint32_t prot;

    if (attrs.user || offset == 8 || (offset >= 0x80 && offset < 0x280)) {
        return MEMTX_ERROR;
    }
    if (offset == 0x28 || offset == 0x70) {
        lmu_prot_write(s, offset == 0x28 ? &s->protse : &s->protrgn,
                       value, attrs, offset == 0x70);
        return MEMTX_OK;
    }
    prot = offset >= 0x300 ? s->protrgn : s->protse;
    if (!tricore_prot_unlocked(prot, attrs)) {
        qemu_irq_pulse(s->apu_alarm);
        return MEMTX_OK;
    }
    lmu_write_word(s, offset, value);
    if (size == 8) {
        lmu_write_word(s, offset + 4, value >> 32);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps lmu_ops = {
    .read_with_attrs = lmu_read,
    .write_with_attrs = lmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8,
               .accepts = lmu_valid_access },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void lmu_reset(DeviceState *dev)
{
    TC4xLmuConfigState *s = TC4X_LMU_CFG(dev);

    s->protse = s->memcon = s->protrgn = 0;
    s->sctrl = 0x400;
    for (unsigned n = 0; n < 16; n++) {
        memcpy(&s->regions[n * 8], lmu_defaults, sizeof(lmu_defaults));
    }
    memcpy(s->shadow, lmu_defaults, sizeof(s->shadow));
    tricore_sri_tlb_flush();
}

static void lmu_init_done(void *opaque, int n, int level)
{
    TC4xLmuConfigState *s = TC4X_LMU_CFG(opaque);
    uint32_t *prot[] = { &s->protse, &s->protrgn };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void lmu_init(Object *obj)
{
    TC4xLmuConfigState *s = TC4X_LMU_CFG(obj);

    memory_region_init_io(&s->mmio, obj, &lmu_ops, s,
                          TYPE_TC4X_LMU_CFG, 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    qdev_init_gpio_in_named(DEVICE(obj), lmu_init_done,
                            "init-done", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->apu_alarm, "apu-alarm", 1);
}

static int lmu_pre_load(void *opaque)
{
    TC4xLmuConfigState *s = opaque;

    s->shadow_loaded = false;
    return 0;
}

static int lmu_shadow_post_load(void *opaque, int version_id)
{
    TC4X_LMU_CFG(opaque)->shadow_loaded = true;
    return 0;
}

static int lmu_post_load(void *opaque, int version_id)
{
    TC4xLmuConfigState *s = opaque;

    if (!s->shadow_loaded) {
        /* The old model had only an active array. Preserve it exactly and
         * seed the newly introduced shadow from its selected entry. */
        memcpy(s->shadow, &s->regions[((s->protrgn >> 8) & 15) * 8],
               sizeof(s->shadow));
    }
    tricore_sri_tlb_flush();
    return 0;
}

static bool lmu_shadow_needed(void *opaque)
{
    return true;
}

static const VMStateDescription vmstate_lmu_shadow = {
    .name = TYPE_TC4X_LMU_CFG "/shadow",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = lmu_shadow_needed,
    .post_load = lmu_shadow_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(shadow, TC4xLmuConfigState, 8),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_lmu = {
    .name = TYPE_TC4X_LMU_CFG,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = lmu_pre_load,
    .post_load = lmu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(protse, TC4xLmuConfigState),
        VMSTATE_UINT32(memcon, TC4xLmuConfigState),
        VMSTATE_UINT32(sctrl, TC4xLmuConfigState),
        VMSTATE_UINT32(protrgn, TC4xLmuConfigState),
        VMSTATE_UINT32_ARRAY(regions, TC4xLmuConfigState, 128),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_lmu_shadow,
        NULL
    },
};

static void lmu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, lmu_reset);
    dc->vmsd = &vmstate_lmu;
}

static const TypeInfo lmu_info = {
    .name = TYPE_TC4X_LMU_CFG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xLmuConfigState),
    .instance_init = lmu_init,
    .class_init = lmu_class_init,
};

static void lmu_register_types(void)
{
    type_register_static(&lmu_info);
}
type_init(lmu_register_types)

/* TC4Z: six 512 KiB LMU banks, with shared cached/uncached permissions. */
#define LMU_SRAM_BASE 0x90400000u
#define LMU_SRAM_NATIVE_SIZE (3 * MiB)
#define LMU_SRAM_IMAGE_SIZE (5 * MiB)

bool tc4x_lmu_memory_check(void *opaque, uint32_t address, unsigned size,
                          unsigned access, MemTxAttrs attrs, bool report)
{
    TC4xLmuMemory *s = opaque;
    uint64_t start = address & ~0x20000000u;
    uint64_t end = start + size;

    if (access == (TRICORE_MPU_READ | TRICORE_MPU_WRITE) &&
        address >= 0xfb000000u && address < 0xfb060000u &&
        ((address & 0xffff) == 0x28 || (address & 0xffff) == 0x70)) {
        if (report) {
            BQL_LOCK_GUARD();
            qemu_irq_pulse(s->config[(address - 0xfb000000u) >> 16].apu_alarm);
        }
        return false;
    }
    /* The extra image-compatibility storage has no asserted bank geometry. */
    if (end <= LMU_SRAM_BASE || start >= LMU_SRAM_BASE + LMU_SRAM_NATIVE_SIZE) {
        return true;
    }
    /* An unrelated CPU/DLMU/DSPR access touches no LMU state. Acquire
     * the device lock only for LMU permission registers or an alarm. */
    BQL_LOCK_GUARD();
    start = MAX(start, LMU_SRAM_BASE);
    end = MIN(end, LMU_SRAM_BASE + LMU_SRAM_NATIVE_SIZE);
    while (start < end) {
        unsigned bank = (start - LMU_SRAM_BASE) / (512 * KiB);
        TC4xLmuConfigState *cfg = &s->config[bank];
        bool read_ok = !(access & (TRICORE_MPU_READ | TRICORE_MPU_EXEC));
        bool write_ok = !(access & TRICORE_MPU_WRITE);

        /* All matching regions contribute grants (UM 10, overlapping APUs).
         * Boundaries are 64-byte aligned; a fragment crossing a boundary
         * needs a grant in each covered granule. Wider bus beat grouping
         * remains a separate fidelity question. */
        for (unsigned r = 0; r < 16; r++) {
            uint32_t *entry = &cfg->regions[r * 8];
            if (start >= entry[6] && start < entry[7]) {
                read_ok |= tricore_apu_allowed(entry, attrs, false);
                write_ok |= tricore_apu_allowed(entry, attrs, true);
            }
            if (read_ok && write_ok) {
                break;
            }
        }
        if (!read_ok || !write_ok) {
            if (report) {
                qemu_irq_pulse(cfg->apu_alarm);
            }
            return false;
        }
        start = MIN(end, (start | 63) + 1);
    }
    return true;
}

static MemTxResult lmu_memory_read(void *opaque, hwaddr offset, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    TC4xLmuMemory *s = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(s->ram);

    *value = 0;
    if (!tc4x_lmu_memory_check(s, LMU_SRAM_BASE + offset, size,
                               TRICORE_MPU_READ, attrs, true)) {
        return MEMTX_ERROR;
    }
    for (unsigned n = 0; n < size; n++) {
        *value |= (uint64_t)ram[offset + n] << (n * 8);
    }
    return MEMTX_OK;
}

static MemTxResult lmu_memory_write(void *opaque, hwaddr offset, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    TC4xLmuMemory *s = opaque;
    uint8_t bytes[8];

    if (tc4x_lmu_memory_check(s, LMU_SRAM_BASE + offset, size,
                              TRICORE_MPU_WRITE, attrs, true)) {
        for (unsigned n = 0; n < size; n++) {
            bytes[n] = value >> (n * 8);
        }
        return address_space_write(&s->internal_as, offset, attrs, bytes, size);
    }
    /* APU write denial inhibits data and raises an alarm, without a DAE. */
    return MEMTX_OK;
}

static const MemoryRegionOps lmu_memory_ops = {
    .read_with_attrs = lmu_memory_read,
    .write_with_attrs = lmu_memory_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

bool tc4x_lmu_is_memory_window(MemoryRegion *mr)
{
    /* Strict device identity for GETH DMA, never a general MMIO allowlist. */
    return mr->ops == &lmu_memory_ops;
}

bool tc4x_lmu_memory_init(TC4xLmuMemory *s, Object *owner, MemoryRegion *ram,
                          TC4xLmuConfigState *config, Error **errp)
{
    s->ram = ram;
    s->config = config;
    /* Same owner, RAMBlock name and length as the existing customer image. */
    if (!memory_region_init_ram(ram, owner, "tc4z-lmu",
                                LMU_SRAM_IMAGE_SIZE, errp)) {
        return false;
    }
    address_space_init(&s->internal_as, ram, "tc4z-lmu-internal");
    s->internal_as_initialized = true;
    memory_region_init_io(&s->window, owner, &lmu_memory_ops, s,
                          "tc4z-lmu-sri", LMU_SRAM_IMAGE_SIZE);
    return true;
}
