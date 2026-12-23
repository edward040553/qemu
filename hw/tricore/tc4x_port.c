/*
 * TC4 PORT digital pad and access-control model (TC4Dx UM chapter 47).
 * Pin SFR availability comes from the TC4Z headers, not package bondout.
 * The model exposes functional digital levels; it has no analog/electrical
 * timing, LVDS, wakeup, HWSEL takeover or emergency-stop implementation yet.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/tricore/tc4x_port.h"
#include "target/tricore/cpu.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define REG(s, a) ((s)->regs[(a) / 4])
#define PAD(p, r) (0x300 + (p) * 0x10 + (r))
#define GROUP(g, r) (0x90 + (g) * 0x20 + (r))

static uint16_t port_levels(TC4xPortState *s, uint16_t *enabled)
{
    uint16_t levels = 0, drive = 0;

    for (unsigned p = 0; p < 16; p++) {
        uint16_t bit = 1u << p;
        uint32_t cfg = REG(s, PAD(p, 4));
        unsigned mode = (cfg >> 4) & 15;
        bool output = cfg & 1;
        bool value = mode ? !!(s->alt[p] & (1u << (mode - 1))) :
                            !!(REG(s, 0x20) & bit);
        bool driving = output && (!(cfg & 2) || !value);

        if (!(s->pin_mask & bit) || (REG(s, 0x2c) & bit)) {
            continue;
        }
        if (driving) {
            drive |= bit;
        } else if (s->input_connected & bit) {
            value = s->input_value & bit;
        } else {
            /* Floating digital inputs use a deterministic zero. Pull-ups
             * apply only in input mode, not to released open-drain outputs. */
            value = !output && (mode & 3) == 2;
        }
        if (value) {
            levels |= bit;
        }
    }
    if (enabled) {
        *enabled = drive;
    }
    return levels;
}

static void port_update(TC4xPortState *s)
{
    uint16_t drive, levels = port_levels(s, &drive);

    for (unsigned p = 0; p < 16; p++) {
        qemu_set_irq(s->out[p], !!(levels & (1u << p)));
        qemu_set_irq(s->output_enable[p], !!(drive & (1u << p)));
    }
}

static void port_input(void *opaque, int pin, int level)
{
    TC4xPortState *s = opaque;
    uint16_t bit = 1u << pin;

    /* -1 releases an externally driven input. */
    if (!!(s->input_connected & bit) == (level >= 0) &&
        !!(s->input_value & bit) == (level > 0)) {
        return; /* A stable level must not recurse through board wiring. */
    }
    s->input_connected = (s->input_connected & ~bit) | (level >= 0 ? bit : 0);
    s->input_value = (s->input_value & ~bit) | (level > 0 ? bit : 0);
    port_update(s);
}

static void port_alt_input(void *opaque, int n, int level)
{
    TC4xPortState *s = opaque;
    unsigned p = n / 15, bit = 1u << (n % 15);

    if (!!(s->alt[p] & bit) == !!level) {
        return;
    }
    s->alt[p] = (s->alt[p] & ~bit) | (level ? bit : 0);
    port_update(s);
}

static bool port_pin_allowed(TC4xPortState *s, unsigned pin,
                             MemTxAttrs attrs, bool write)
{
    unsigned group = REG(s, PAD(pin, 8)) & 7;

    return tricore_apu_allowed(&REG(s, GROUP(group, 0)), attrs, write);
}

static uint16_t port_allowed_mask(TC4xPortState *s, MemTxAttrs attrs, bool write)
{
    uint16_t mask = 0;

    for (unsigned p = 0; p < 16; p++) {
        if ((s->pin_mask & (1u << p)) && port_pin_allowed(s, p, attrs, write)) {
            mask |= 1u << p;
        }
    }
    return mask;
}

static void port_modify(TC4xPortState *s, uint16_t set, uint16_t clear)
{
    /* SET+CLR is toggle, both in OMR and in PADCFG_GPIO. */
    REG(s, 0x20) = ((REG(s, 0x20) | set) & ~clear) |
                  (~REG(s, 0x20) & set & clear);
    REG(s, 0x20) &= s->pin_mask;
    port_update(s);
}

static void port_kernel_reset(TC4xPortState *s, uint32_t cause)
{
    REG(s, 0x20) = 0;
    for (unsigned p = 0; p < 16; p++) {
        REG(s, PAD(p, 4)) = 0; /* HWCFG[6]=0: input, tristate. */
        REG(s, PAD(p, 0xc)) = 0;
        /* ACCEN survives a kernel reset (UM table 2443 and ACCEN reset). */
    }
    REG(s, 4) &= ~1u;
    REG(s, 8) = 0;
    REG(s, 0xc) |= cause;
    port_update(s);
}

static void port_reset_group(void *opaque, int group, int level)
{
    TC4xPortState *s = opaque;
    uint8_t bit = 1u << group;
    bool rising = level && !(s->reset_group_level & bit);

    s->reset_group_level = (s->reset_group_level & ~bit) | (level ? bit : 0);
    if (rising && (REG(s, 4) & (bit << 8))) {
        port_kernel_reset(s, bit << 8);
    }
}

static void port_application_reset(void *opaque, int n, int level)
{
    TC4X_PORT(opaque)->application_reset = level;
}

static bool port_defined(TC4xPortState *s, unsigned off)
{
    if (off < 0x88 || off == 0x190 || off == 0x19c) {
        return true;
    }
    if (off >= 0x90 && off < 0x190) {
        return ((off - 0x90) & 0x1f) != 0x18;
    }
    return off >= 0x300 && (s->pin_mask & (1u << ((off - 0x300) / 16)));
}

static bool port_se_allowed(TC4xPortState *s, MemTxAttrs attrs)
{
    return !attrs.user && tricore_prot_unlocked(REG(s, 0x30), attrs);
}

static MemTxResult port_read(void *opaque, hwaddr offset, uint64_t *value,
                              unsigned size, MemTxAttrs attrs)
{
    TC4xPortState *s = opaque;
    unsigned off = offset & ~3u;
    uint32_t result = 0;

    *value = 0;
    if (!port_defined(s, off)) {
        return MEMTX_ERROR;
    }
    if (off == 4 || off == 8 || off == 0xc) {
        if (!port_se_allowed(s, attrs)) {
            return MEMTX_ERROR;
        }
    }
    if (off >= 0x300) {
        unsigned p = (off - 0x300) / 16;

        if ((off & 0xf) != 8 && !port_pin_allowed(s, p, attrs, false)) {
            qemu_irq_pulse(s->alarm);
            return MEMTX_OK;
        }
        result = (off & 0xf) == 0 ?
                 ((REG(s, 0x20) >> p) & 1) |
                 (((port_levels(s, NULL) >> p) & 1) << 8) : REG(s, off);
    } else if (off == 0x20 || off == 0x24 || off == 0x28) {
        uint16_t allowed = port_allowed_mask(s, attrs, false);

        result = off == 0x20 ? REG(s, off) :
                 off == 0x24 ? port_levels(s, NULL) : 0;
        result &= allowed;
        if (allowed != s->pin_mask) {
            qemu_irq_pulse(s->alarm);
        }
    } else if (off == 0) {
        result = 0x00c8c000;
    } else if (off == 4 || off == 8 || off == 0xc ||
               off == 0x2c || off == 0x30 || off == 0x34 ||
               (off >= 0x90 && off < 0x190)) {
        result = REG(s, off);
    } else if (off != 0x3c && off != 0x40 && off != 0x44) {
        qemu_log_mask(LOG_UNIMP, "tc4x-port: read register %03x not modeled\n", off);
    }
    *value = result >> ((offset & 3) * 8);
    return MEMTX_OK;
}

static MemTxResult port_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size, MemTxAttrs attrs)
{
    TC4xPortState *s = opaque;
    unsigned off = offset & ~3u, shift = (offset & 3) * 8;
    uint32_t mask = (UINT32_MAX >> (32 - size * 8)) << shift;
    uint32_t written = (uint32_t)value << shift;
    uint32_t merged = (REG(s, off) & ~mask) | (written & mask);

    if (!port_defined(s, off) || off == 0 || off == 0xc ||
        off == 0x14 || off == 0x18 || off == 0x24 || off == 0x28) {
        return MEMTX_ERROR;
    }
    if (off >= 0x300) {
        unsigned p = (off - 0x300) / 16, kind = off & 0xf;
        unsigned group = REG(s, PAD(p, 8)) & 7;

        if (kind == 8) {
            if (!port_se_allowed(s, attrs)) {
                return MEMTX_ERROR;
            }
            REG(s, off) = merged & 7;
        } else {
            if (!port_pin_allowed(s, p, attrs, true)) {
                qemu_irq_pulse(s->alarm);
                return MEMTX_OK;
            }
            if (kind == 0) {
                port_modify(s, (written & 4) ? 1u << p : 0,
                               (written & 8) ? 1u << p : 0);
            } else {
                if (attrs.user || !tricore_prot_unlocked(
                                      REG(s, GROUP(group, 0x1c)), attrs)) {
                    return MEMTX_ERROR;
                }
                REG(s, off) = merged & (kind == 4 ? 0x377f3 : 0x33);
                if (kind == 0xc && merged) {
                    qemu_log_mask(LOG_UNIMP, "tc4x-port: emergency-stop action not modeled\n");
                }
                port_update(s);
            }
        }
    } else if (off == 0x20 || off == 0x3c || off == 0x40 || off == 0x44) {
        uint16_t allowed = port_allowed_mask(s, attrs, true);
        uint16_t set = off == 0x40 ? 0 : written;
        uint16_t clear = off == 0x44 ? 0 : written >> 16;
        uint16_t affected = off == 0x20 ? mask : set | clear;

        if (affected & s->pin_mask & ~allowed) {
            qemu_irq_pulse(s->alarm);
        }
        if (off == 0x20) {
            REG(s, off) = (REG(s, off) & ~(mask & allowed)) |
                          (written & mask & allowed);
            port_update(s);
        } else {
            port_modify(s, set & allowed, clear & allowed);
        }
    } else if (off == 0x30 || (off >= 0x90 && off < 0x190 &&
                              ((off - 0x90) & 0x1f) == 0x1c)) {
        /* Command strobes in PROT must come from this transaction. */
        if (attrs.user || !tricore_prot_write(&REG(s, off), merged, attrs)) {
            return MEMTX_ERROR;
        }
    } else if (off >= 0x90 && off < 0x190) {
        unsigned r = (off - 0x90) & 0x1f;
        uint32_t bits = r == 4 || r == 0xc ? 0xff :
                        r >= 0x10 ? 0x00ff00ff : UINT32_MAX;

        if (!port_se_allowed(s, attrs)) {
            return MEMTX_ERROR;
        }
        REG(s, off) = merged & bits;
    } else if (off == 4 || off == 8 || off == 0x2c || off == 0x34) {
        if (!port_se_allowed(s, attrs)) {
            return MEMTX_ERROR;
        }
        if (off == 4) {
            REG(s, off) = merged & 0xf01;
        } else if (off == 8) {
            REG(s, off) = merged & 1;
            if (written & (1u << 31)) {
                REG(s, 0xc) = 0;
            }
        } else {
            REG(s, off) = merged & s->pin_mask;
        }
        if ((REG(s, 4) & REG(s, 8)) & 1) {
            port_kernel_reset(s, 1);
        }
        port_update(s);
    } else {
        qemu_log_mask(LOG_UNIMP, "tc4x-port: write register %03x not modeled\n", off);
    }
    return MEMTX_OK;
}

static void port_reset(DeviceState *dev)
{
    TC4xPortState *s = TC4X_PORT(dev);
    uint32_t pdisc = REG(s, 0x2c), pcsr = REG(s, 0x34);
    memset(s->regs, 0, sizeof(s->regs));
    if (s->application_reset) {
        REG(s, 0x2c) = pdisc;
        REG(s, 0x34) = pcsr;
    }
    s->application_reset = false;
    for (unsigned g = 0; g < 8; g++) {
        REG(s, GROUP(g, 0)) = 0x10000003;
        REG(s, GROUP(g, 8)) = UINT32_MAX;
        REG(s, GROUP(g, 0xc)) = 0xff;
        REG(s, GROUP(g, 0x10)) = REG(s, GROUP(g, 0x14)) = 0x00ff00ff;
    }
    s->reset_group_level = 0;
    /* External levels belong to the board and survive a controller reset. */
    qemu_set_irq(s->alarm, 0);
    port_update(s);
}

static int port_post_load(void *opaque, int version)
{
    port_update(opaque);
    return 0;
}

static const VMStateDescription vmstate_port = {
    .name = TYPE_TC4X_PORT, .version_id = 1, .minimum_version_id = 1,
    .post_load = port_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, TC4xPortState, 0x400 / 4),
        VMSTATE_UINT16(input_value, TC4xPortState),
        VMSTATE_UINT16(input_connected, TC4xPortState),
        VMSTATE_UINT16_ARRAY(alt, TC4xPortState, 16),
        VMSTATE_UINT8(reset_group_level, TC4xPortState),
        VMSTATE_BOOL(application_reset, TC4xPortState),
        VMSTATE_END_OF_LIST()
    }
};

static const MemoryRegionOps port_ops = {
    .read_with_attrs = port_read, .write_with_attrs = port_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void port_init_done(void *opaque, int n, int level)
{
    TC4xPortState *s = TC4X_PORT(opaque);
    uint32_t *prot[] = {
        &REG(s, 0x30), &REG(s, 0xac), &REG(s, 0xcc), &REG(s, 0xec),
        &REG(s, 0x10c), &REG(s, 0x12c), &REG(s, 0x14c), &REG(s, 0x16c),
        &REG(s, 0x18c),
    };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void port_init(Object *obj)
{
    TC4xPortState *s = TC4X_PORT(obj);
    DeviceState *dev = DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &port_ops, s, TYPE_TC4X_PORT, 0x400);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    qdev_init_gpio_in_named(DEVICE(obj), port_init_done,
                            "init-done", 1);
    qdev_init_gpio_in_named(dev, port_input, "pin", 16);
    qdev_init_gpio_in_named(dev, port_alt_input, "alt", 16 * 15);
    qdev_init_gpio_in_named(dev, port_reset_group, "reset-group", 4);
    qdev_init_gpio_in_named(dev, port_application_reset, "application-reset", 1);
    qdev_init_gpio_out_named(dev, s->out, "out", 16);
    qdev_init_gpio_out_named(dev, s->output_enable, "output-enable", 16);
    qdev_init_gpio_out_named(dev, &s->alarm, "alarm", 1);
}

static const Property port_properties[] = {
    DEFINE_PROP_UINT16("pin-mask", TC4xPortState, pin_mask, 0xffff),
};

static void port_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_props(dc, port_properties);
    device_class_set_legacy_reset(dc, port_reset);
    dc->vmsd = &vmstate_port;
}

static const TypeInfo port_type = {
    .name = TYPE_TC4X_PORT, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xPortState), .instance_init = port_init,
    .class_init = port_class_init,
};

static void port_register(void)
{
    type_register_static(&port_type);
}
type_init(port_register)
