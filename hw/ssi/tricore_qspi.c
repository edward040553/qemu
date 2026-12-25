/*
 * TC3xx QSPI master subset: short/continuous bit frames, four-entry FIFOs,
 * bit-serial SSI bus, virtual transfer timing, CS and five service requests.
 * Source: TC3xx User Manual V2.0, chapter 37; TC39xB iLLD register layout.
 * Long/XXL, slave, DMA, protection and electrical clock edges are pending.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/ssi/tricore_qspi.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/bitops.h"
#include "qemu/module.h"
#include "migration/vmstate.h"

enum {
    CLC = 0x00, ID = 0x08, GLOBALCON = 0x10, GLOBALCON1 = 0x14,
    BACON = 0x18, ECON0 = 0x20, STATUS = 0x40, STATUS1 = 0x44,
    SSOC = 0x48, FLAGSCLEAR = 0x54, MIXENTRY = 0x5c,
    BACONENTRY = 0x60, DATA0 = 0x64, DATA7 = 0x80,
    RXEXIT = 0x90, RXEXITD = 0x94, KRSTCLR = 0xec,
    KRST1 = 0xf0, KRST0 = 0xf4, ACCEN0 = 0xfc,
};
#define R(s, reg) ((s)->regs[(reg) / 4])
#define TXF (1u << 9)
#define RXF (1u << 10)
#define EN (1u << 24)
#define CLKSEL (1u << 29)
#define TX_OVERFLOW 8
#define RX_OVERFLOW 32
#define RX_UNDERFLOW 64

static void qspi_kick(TriCoreQSPIState *s);

static void qspi_flag(TriCoreQSPIState *s, uint32_t bits)
{
    uint32_t enabled = R(s, GLOBALCON1);

    R(s, STATUS) |= bits;
    if (bits & enabled & TXF) {
        qemu_irq_pulse(s->irq[0]);
    }
    if (bits & enabled & RXF) {
        qemu_irq_pulse(s->irq[1]);
    }
    if (bits & enabled & 0x1ff) {
        qemu_irq_pulse(s->irq[2]);
    }
    if (bits & enabled & ((1u << 11) | (1u << 12))) {
        qemu_irq_pulse(s->irq[3]);
    }
    if (bits & enabled & (1u << 15)) {
        qemu_irq_pulse(s->irq[4]);
    }
}

static void qspi_phase_event(TriCoreQSPIState *s, unsigned event)
{
    uint32_t con = R(s, GLOBALCON1);

    if (((con >> 20) & 7) == event) {
        qspi_flag(s, 1u << 11);
        if (R(s, BACON) & (1u << 20)) {
            qspi_flag(s, 1u << 15);
        }
    }
    if (((con >> 23) & 7) == event) {
        qspi_flag(s, 1u << 12);
    }
}

static void qspi_cs_update(TriCoreQSPIState *s)
{
    uint32_t ssoc = R(s, SSOC);
    unsigned i;

    for (i = 0; i < 16; i++) {
        bool active = s->selected && s->selected_cs == i &&
                      (ssoc & (1u << (16 + i)));
        bool active_high = (ssoc >> i) & 1;

        qemu_set_irq(s->cs[i], active ? active_high : !active_high);
    }
}

static void qspi_tx_event(TriCoreQSPIState *s, unsigned before, bool write)
{
    unsigned mode = (R(s, GLOBALCON1) >> 26) & 3;
    unsigned threshold = ((R(s, GLOBALCON1) >> 16) & 3) + 1;
    bool fire = false;

    if (mode == 1) {
        fire = write ? s->tx_count < 4 : before == 4;
    } else if (!write && mode == 2) {
        fire = before >= threshold && s->tx_count < threshold;
    } else if (!write && mode == 0) {
        fire = s->tx_count <= threshold;
    }
    if (fire) {
        qspi_flag(s, TXF);
    }
}

static void qspi_rx_event(TriCoreQSPIState *s, unsigned before, bool write)
{
    unsigned mode = (R(s, GLOBALCON1) >> 28) & 3;
    unsigned threshold = (R(s, GLOBALCON1) >> 18) & 3;
    bool fire = false;

    if (mode == 1) {
        fire = write ? before == 0 : s->rx_count != 0;
    } else if (write && mode == 2) {
        fire = before <= threshold && s->rx_count > threshold;
    } else if (write && mode == 0) {
        fire = s->rx_count >= threshold;
    }
    if (fire) {
        qspi_flag(s, RXF);
    }
}

static void qspi_complete(void *opaque)
{
    TriCoreQSPIState *s = opaque;
    uint32_t bacon = s->pending_bacon;
    unsigned nbits = MAX(2, ((bacon >> 23) & 31) + 1);
    uint32_t received = 0;
    unsigned i, before = s->rx_count;

    for (i = 0; i < nbits; i++) {
        unsigned shift = (bacon & (1u << 21)) ? nbits - 1 - i : i;
        unsigned txbit = (s->pending >> shift) & 1;
        unsigned rxbit = (R(s, GLOBALCON) & (1u << 14)) ? txbit :
                         ssi_transfer(s->bus, txbit) & 1;

        received |= rxbit << shift;
    }
    R(s, STATUS1) = nbits;
    if (s->pending_econ & (1u << 14)) {
        uint32_t mask = nbits == 32 ? UINT32_MAX : (1u << nbits) - 1;
        unsigned odd = (bacon >> 19) & 1;
        unsigned txparity = (ctpop32(s->pending & mask) & 1) ^ odd;
        unsigned rxparity = (R(s, GLOBALCON) & (1u << 14)) ? txparity :
                            ssi_transfer(s->bus, txparity) & 1;
        R(s, STATUS1) |= (rxparity << 26) | (txparity << 27);
        if (rxparity != ((ctpop32(received) & 1) ^ odd)) {
            qspi_flag(s, 1);
        }
    }
    s->busy = false;
    qspi_phase_event(s, 4); /* receive buffer filled */
    if (s->rx_count == 4) {
        qspi_flag(s, RX_OVERFLOW);
    } else {
        s->rx[(s->rx_head + s->rx_count) % 4] = received;
        s->rx_count++;
        qspi_rx_event(s, before, true);
    }
    if (bacon & 1) {
        s->selected = false;
        qspi_cs_update(s);
        qspi_phase_event(s, 5); /* end of frame */
    }
    qspi_kick(s);
}

static int64_t qspi_duration(TriCoreQSPIState *s, uint32_t bacon, bool start)
{
    uint32_t econ = s->regs[(ECON0 / 4) + ((bacon >> 28) & 7)];
    uint64_t ticks = (MAX(2, ((bacon >> 23) & 31) + 1) + ((econ >> 14) & 1)) *
                     (uint64_t)((R(s, GLOBALCON) & 255) + 1) *
                     ((econ & 63) + 1) *
                     (((econ >> 6) & 3) + 1 + ((econ >> 8) & 3) +
                      ((econ >> 10) & 3));

    if (start) {
        ticks += (1u << (((bacon >> 1) & 7) * 2)) *
                  (((bacon >> 4) & 7) + 1);
        ticks += (1u << (((bacon >> 7) & 7) * 2)) *
                  (((bacon >> 10) & 7) + 1);
    }
    ticks += (1u << (((bacon >> 13) & 7) * 2)) *
              (((bacon >> 16) & 7) + 1);
    return MAX(1, clock_ticks_to_ns(s->fper, ticks));
}

static void qspi_kick(TriCoreQSPIState *s)
{
    if (s->busy || (R(s, CLC) & 2) ||
        (R(s, GLOBALCON) & (EN | CLKSEL)) != (EN | CLKSEL) ||
        ((R(s, GLOBALCON) >> 25) & 3) != 0 || clock_get_hz(s->fper) == 0) {
        return;
    }
    while (s->tx_count) {
        unsigned pos = s->tx_head, before = s->tx_count;
        uint32_t bacon, econ;
        bool start;

        if (!s->tx_config[pos] && s->rx_count == 4 &&
            (R(s, GLOBALCON) & (1u << 21))) {
            return;
        }
        s->tx_head = (s->tx_head + 1) % 4;
        s->tx_count--;
        qspi_tx_event(s, before, false);
        if (s->tx_config[pos]) {
            R(s, BACON) = s->tx[pos];
            continue;
        }
        bacon = R(s, BACON);
        econ = s->regs[(ECON0 / 4) + ((bacon >> 28) & 7)];
        if ((bacon & (1u << 22)) || (econ & 0xc0000000) ||
            (R(s, GLOBALCON) & (1u << 9))) {
            qemu_log_mask(LOG_UNIMP,
                          "tricore-qspi: long/endian/status mode pending\n");
            qspi_flag(s, 2);
            continue;
        }
        start = !s->selected;
        if (s->selected && s->selected_cs != bacon >> 28) {
            qspi_flag(s, 2); /* no channel switch inside a continuous frame */
            continue;
        }
        s->selected = true;
        s->selected_cs = bacon >> 28;
        s->pending = s->tx[pos];
        s->pending_bacon = bacon;
        s->pending_econ = econ;
        s->busy = true;
        qspi_cs_update(s);
        if (start) {
            qspi_phase_event(s, 2);
        }
        qspi_phase_event(s, 3);
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  qspi_duration(s, bacon, start));
        return;
    }
}

static void qspi_push(TriCoreQSPIState *s, uint32_t value, bool config)
{
    unsigned before = s->tx_count;

    if (before == 4) {
        qspi_flag(s, TX_OVERFLOW);
        return;
    }
    s->tx[(s->tx_head + before) % 4] = value;
    s->tx_config[(s->tx_head + before) % 4] = config;
    s->tx_count++;
    qspi_tx_event(s, before, true);
    qspi_kick(s);
}

static uint64_t qspi_read(void *opaque, hwaddr offset, unsigned size)
{
    TriCoreQSPIState *s = opaque;
    hwaddr reg = offset & ~3;
    uint32_t value = 0;

    if (reg == STATUS) {
        value = R(s, STATUS) | (s->tx_count << 16) | (s->rx_count << 19) |
                (s->selected_cs << 22) | ((s->busy ? 4u : 0u) << 28);
    } else if (reg == RXEXIT || reg == RXEXITD) {
        unsigned before = s->rx_count;

        value = before ? s->rx[s->rx_head] : UINT32_MAX;
        if (reg == RXEXIT) {
            if (before) {
                s->rx_head = (s->rx_head + 1) % 4;
                s->rx_count--;
                qspi_rx_event(s, before, false);
                qspi_kick(s);
            } else {
                qspi_flag(s, RX_UNDERFLOW);
            }
        }
    } else if (reg != FLAGSCLEAR && reg != MIXENTRY && reg != BACONENTRY &&
               !(reg >= DATA0 && reg <= DATA7)) {
        value = s->regs[reg / 4];
    }
    return (value >> ((offset & 3) * 8)) & ((1ULL << (size * 8)) - 1);
}

static void qspi_flush(TriCoreQSPIState *s)
{
    timer_del(s->timer);
    s->tx_count = s->rx_count = s->tx_head = s->rx_head = 0;
    s->busy = s->selected = false;
    s->mix_config = true;
    s->selected_cs = 0;
    R(s, STATUS) = R(s, STATUS1) = 0;
    qspi_cs_update(s);
}

static void qspi_reset(DeviceState *dev)
{
    TriCoreQSPIState *s = TRICORE_QSPI(dev);
    unsigned i;

    memset(s->regs, 0, sizeof(s->regs));
    R(s, CLC) = 3;
    R(s, ID) = 0x00c0c000; /* documented type/number; revision not asserted */
    R(s, GLOBALCON) = 0x000f30ff;
    R(s, GLOBALCON1) = 0x00050000;
    R(s, BACON) = 0x0f871c71;
    R(s, ACCEN0) = UINT32_MAX;
    for (i = 0; i < 8; i++) {
        s->regs[(ECON0 / 4) + i] = 0x1450;
    }
    qspi_flush(s);
}

static void qspi_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    TriCoreQSPIState *s = opaque;
    hwaddr reg = offset & ~3;
    unsigned shift = (offset & 3) * 8;
    uint32_t mask = ((1ULL << (size * 8)) - 1) << shift;
    uint32_t bits = value << shift;

    if (reg == BACONENTRY || (reg >= DATA0 && reg <= DATA7)) {
        qspi_push(s, bits, reg == BACONENTRY);
        return;
    }
    if (reg == MIXENTRY) {
        bool config = s->mix_config;

        /* MIX_ENTRY short mode: configuration then one data entry. */
        if (config && (!(bits & 1) || (bits & (1u << 22)))) {
            qemu_log_mask(LOG_UNIMP, "tricore-qspi: MIX long mode pending\n");
            qspi_flag(s, 2);
            return;
        }
        if (s->tx_count < 4) {
            s->mix_config = !config;
        }
        qspi_push(s, bits, config);
        return;
    }
    if (reg == FLAGSCLEAR) {
        R(s, STATUS) &= ~(bits & 0x9fff);
        return;
    }
    if (reg == STATUS) {
        qspi_flag(s, bits & 0x9fff);
        return;
    }
    if (reg == ID || reg == BACON || reg == RXEXIT || reg == RXEXITD ||
        reg == STATUS1) {
        return;
    }
    if (reg == KRSTCLR) {
        if (bits & 1) {
            R(s, KRST0) &= ~2;
        }
        return;
    }
    s->regs[reg / 4] = (s->regs[reg / 4] & ~mask) | (bits & mask);
    if (reg == CLC) {
        R(s, CLC) &= 9; /* DISR/EDIS writable, DISS hardware-owned. */
        R(s, CLC) |= (R(s, CLC) & 1) << 1;
    } else if (reg == GLOBALCON && (bits >> 30)) {
        unsigned reset = bits >> 30;

        if (R(s, GLOBALCON) & CLKSEL) {
            if (reset == 1) {
                qspi_flush(s);
                R(s, GLOBALCON) &= ~0xc0000000u;
            } else {
                qspi_reset(DEVICE(s));
            }
        }
    } else if ((reg == KRST0 || reg == KRST1) &&
               (R(s, KRST0) & R(s, KRST1) & 1)) {
        qspi_reset(DEVICE(s));
        R(s, KRST0) = 2;
    } else if (reg == GLOBALCON && ((R(s, GLOBALCON) >> 25) & 3)) {
        qemu_log_mask(LOG_UNIMP, "tricore-qspi: only master mode implemented\n");
    } else if (reg == SSOC) {
        qspi_cs_update(s);
    } else if (reg != GLOBALCON && reg != GLOBALCON1 && reg != KRST0 &&
               reg != KRST1 && !(reg >= ECON0 && reg < ECON0 + 32)) {
        qemu_log_mask(LOG_UNIMP, "tricore-qspi: offset 0x%" HWADDR_PRIx
                      " has no implemented side effects\n", reg);
    }
    qspi_kick(s);
}

static const MemoryRegionOps qspi_ops = {
    .read = qspi_read, .write = qspi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void qspi_clock_update(void *opaque, ClockEvent event)
{
    /* A frame already in flight uses its start frequency. */
    qspi_kick(opaque);
}

static void qspi_init(Object *obj)
{
    TriCoreQSPIState *s = TRICORE_QSPI(obj);
    unsigned i;

    memory_region_init_io(&s->iomem, obj, &qspi_ops, s, TYPE_TRICORE_QSPI, 0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (i = 0; i < 5; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    qdev_init_gpio_out_named(DEVICE(obj), s->cs, "cs", 16);
    s->bus = ssi_create_bus(DEVICE(obj), "bit-spi");
    s->fper = qdev_init_clock_in(DEVICE(obj), "fper", qspi_clock_update,
                                  s, ClockUpdate);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, qspi_complete, s);
}

static void qspi_finalize(Object *obj)
{
    timer_free(TRICORE_QSPI(obj)->timer);
}

static const VMStateDescription qspi_vmstate = {
    .name = TYPE_TRICORE_QSPI,
    .unmigratable = true,
};

static void qspi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, qspi_reset);
    dc->vmsd = &qspi_vmstate;
}

static const TypeInfo qspi_info = {
    .name = TYPE_TRICORE_QSPI, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TriCoreQSPIState),
    .instance_init = qspi_init, .instance_finalize = qspi_finalize,
    .class_init = qspi_class_init,
};

static void qspi_register_types(void)
{
    type_register_static(&qspi_info);
}
type_init(qspi_register_types)
