/*
 * TC4Z I2C master: TC4ZxA SFR layout, FIFO and protocol service requests.
 * Standard/fast-mode seven-bit transfers use the QEMU I2C bus. Electrical
 * timing, slave mode, ten-bit addressing and high-speed mode are not modeled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_i2c.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "cpu.h"
#include "system/tc4x_timeline.h"

enum {
    CLC1 = 0x00, RUNCTRL = 0x10, ENDDCTRL = 0x14,
    FDIVCFG = 0x18, FDIVHIGHCFG = 0x1c, ADDRCFG = 0x20,
    BUSSTAT = 0x24, FIFOCFG = 0x28, MRPSCTRL = 0x2c,
    RPSSTAT = 0x30, TPSCTRL = 0x34, FFSSTAT = 0x38, TIMCFG = 0x40,
    ERRIRQSM = 0x60, ERRIRQSS = 0x64, ERRIRQSC = 0x68,
    PIRQSM = 0x70, PIRQSS = 0x74, PIRQSC = 0x78,
    RIS = 0x80, IMSC = 0x84, MIS = 0x88, ICR = 0x8c, INTRSET = 0x90,
};
#define REG(s, name) ((s)->reg[(name) / 4])
#define P_NACK (1U << 4)
#define P_TX_END (1U << 5)
#define P_RX (1U << 6)
#define FIFOCFG_CRBC (1U << 18)
#define MNS (1U << 19)
#define SONA (1U << 20)
#define SOPE (1U << 21)

enum { IDLE, TRANSMIT, RECEIVE, STOPPING };

static bool i2c_reset_pending(TC4xI2cState *s)
{
    return s->reset_group_pending || (s->rst[0] & s->rst[1] & 1);
}

static uint32_t i2c_raw(TC4xI2cState *s)
{
    return s->requests | s->forced |
        ((REG(s, ERRIRQSS) & REG(s, ERRIRQSM)) ? 0x10 : 0) |
        ((REG(s, PIRQSS) & REG(s, PIRQSM)) ? 0x20 : 0);
}

static void i2c_update_irq(TC4xI2cState *s)
{
    uint32_t mis = i2c_raw(s) & REG(s, IMSC);
    bool levels[3] = { mis & 0xf, mis & 0x10, mis & 0x20 };

    for (unsigned i = 0; i < 3; i++) {
        if (levels[i] != s->irq_level[i]) {
            s->irq_level[i] = levels[i];
            qemu_set_irq(s->irq[i], levels[i]);
        }
    }
}

static uint64_t i2c_byte_ns(TC4xI2cState *s)
{
    unsigned rmc = (REG(s, CLC1) >> 8) & 0xff;
    unsigned inc = (REG(s, FDIVCFG) >> 16) & 0xff;
    unsigned dec = REG(s, FDIVCFG) & 0x7ff;

    if (i2c_reset_pending(s) || (s->clc & 2) || !REG(s, RUNCTRL) || !rmc || !inc ||
        !clock_get(s->fi2c)) {
        return 0;
    }
    /* Nine SCL cycles per byte, fSCL = fI2C / RMC / (2*DEC/INC+3). */
    return MAX(1, clock_ticks_to_ns(s->fi2c,
               9ULL * rmc * (2 * dec + 3 * inc)) / inc);
}

static void i2c_schedule(TC4xI2cState *s)
{
    uint64_t delay = i2c_byte_ns(s);

    if (i2c_reset_pending(s)) {
        timer_del(s->timer);
        if ((s->clc & 2) || !clock_get(s->fi2c)) {
            timer_del(s->reset_timer);
        } else if (!timer_pending(s->reset_timer)) {
            /* Functional synchronization delay, not pin-level reset timing. */
            timer_mod_ns(s->reset_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                         MAX(1, clock_ticks_to_ns(s->fi2c, 4)));
        }
        return;
    }
    if (!delay || (s->state == IDLE && !s->count)) {
        timer_del(s->timer);
    } else if (!timer_pending(s->timer)) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay);
    }
}

static unsigned i2c_stride(TC4xI2cState *s, bool rx)
{
    return 1U << ((REG(s, FIFOCFG) >> (rx ? 8 : 12)) & 3);
}

static void i2c_request(TC4xI2cState *s)
{
    unsigned words, remain, burst, capacity;
    bool rx = s->reading;

    if (s->requests || !i2c_byte_ns(s)) {
        return;
    }
    capacity = 4 / i2c_stride(s, rx);
    if (!capacity) {
        return;
    }
    burst = 1U << ((REG(s, FIFOCFG) >> (rx ? 0 : 4)) & 3);
    if (rx) {
        words = s->count;
        remain = REG(s, MRPSCTRL) - s->rx_read;
    } else if (s->state == TRANSMIT) {
        words = 8 - s->count;
        remain = REG(s, TPSCTRL) - s->tx_loaded;
    } else {
        return;
    }
    if (!remain || !words) {
        return;
    }
    if (burst > 1 && words >= burst && remain >= burst * capacity) {
        s->requests = remain == burst * capacity ? 4 : 8;
    } else if (burst == 1 || remain < burst * capacity) {
        s->requests = remain <= capacity ? 1 : 2;
    }
    tc4x_timeline_record(TC4X_TL_I2C_REQUEST, 0,
        current_cpu ? current_cpu->cpu_index : -1,
        current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
        s->requests, s->state, s->count, remain);
}

static void i2c_release(TC4xI2cState *s)
{
    if (s->owned) {
        i2c_end_transfer(s->bus);
    }
    s->owned = false;
}

static void i2c_complete(TC4xI2cState *s, bool nack)
{
    s->state = IDLE;
    REG(s, PIRQSS) |= P_TX_END | (nack ? P_NACK : 0);
    if (REG(s, ADDRCFG) & (nack ? SONA : SOPE)) {
        i2c_release(s);
    }
    tc4x_timeline_record(TC4X_TL_I2C_COMPLETE, 0,
        current_cpu ? current_cpu->cpu_index : -1,
        current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
        nack, REG(s, PIRQSS), s->address, s->tx_done);
}

static void i2c_tick(void *opaque)
{
    TC4xI2cState *s = opaque;
    unsigned stride;
    uint8_t byte;

    if (!i2c_byte_ns(s)) {
        return;
    }
    tc4x_timeline_record(TC4X_TL_I2C_TICK, 0,
        current_cpu ? current_cpu->cpu_index : -1,
        current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
        s->state, s->count, s->requests, REG(s, PIRQSS));
    switch (s->state) {
    case STOPPING:
        i2c_release(s);
        s->state = IDLE;
        REG(s, PIRQSS) |= P_TX_END;
        break;
    case TRANSMIT:
        if (!s->count) {
            /* Flow control stretches the transfer until software refills. */
            if (!(REG(s, FIFOCFG) & (1U << 17))) {
                REG(s, ERRIRQSS) |= 4;
            }
            break;
        }
        stride = i2c_stride(s, false);
        byte = s->fifo[s->head] >> (8 * s->byte_pos);
        s->byte_pos += stride;
        s->tx_done++;
        if (s->byte_pos >= 4 || s->tx_done == REG(s, TPSCTRL)) {
            s->byte_pos = 0;
            s->head = (s->head + 1) % 8;
            s->count--;
        }
        if (s->tx_done == 1) {
            bool changed = s->owned && s->address != (byte >> 1);
            s->reading = byte & 1;
            if (changed) {
                /*
                 * QEMU cannot retarget an active START. Release the old
                 * target and start the new one; electrical repeated-START
                 * waveform timing is outside this functional model.
                 */
                i2c_release(s);
            }
            s->address = byte >> 1;
            s->owned = true;
            if (byte >= 0xf0 || s->address == 0) {
                qemu_log_mask(LOG_UNIMP, "tc4x-i2c: unsupported address "
                              "0x%02x\n", byte);
                i2c_complete(s, true);
            } else if (i2c_start_transfer(s->bus, s->address, s->reading)) {
                i2c_complete(s, true);
            } else if (s->reading) {
                s->state = RECEIVE;
                s->head = s->count = s->byte_pos = 0;
                REG(s, PIRQSS) |= P_RX;
            }
        } else if (i2c_send(s->bus, byte)) {
            i2c_complete(s, true);
        }
        if (s->state == TRANSMIT && s->tx_done == REG(s, TPSCTRL)) {
            i2c_complete(s, false);
        }
        break;
    case RECEIVE:
        if (!REG(s, MRPSCTRL)) {
            break;
        }
        if (s->count == 8) {
            if (!(REG(s, FIFOCFG) & (1U << 16))) {
                REG(s, ERRIRQSS) |= 2;
                i2c_nack(s->bus);
                i2c_complete(s, false);
            }
            break;
        }
        stride = i2c_stride(s, true);
        s->rx_word |= (uint32_t)i2c_recv(s->bus) << (8 * s->rx_pos);
        s->rx_pos += stride;
        REG(s, RPSSTAT)++;
        if (s->rx_pos >= 4 || REG(s, RPSSTAT) == REG(s, MRPSCTRL)) {
            s->fifo[(s->head + s->count) % 8] = s->rx_word;
            s->count++;
            s->rx_word = s->rx_pos = 0;
        }
        if (REG(s, RPSSTAT) == REG(s, MRPSCTRL)) {
            i2c_nack(s->bus);
            i2c_complete(s, false);
        }
        break;
    default:
        break;
    }
    i2c_request(s);
    i2c_update_irq(s);
    /* No polling timers while waiting for a software FIFO access. */
    if (s->state == STOPPING || (s->state == TRANSMIT && s->count) ||
        (s->state == RECEIVE && REG(s, MRPSCTRL) && s->count < 8)) {
        i2c_schedule(s);
    }
}

static void i2c_abort(TC4xI2cState *s)
{
    timer_del(s->timer);
    i2c_release(s);
    s->state = IDLE;
    s->reading = false;
    s->head = s->count = s->byte_pos = s->rx_pos = 0;
    s->rx_word = 0;
    s->tx_loaded = s->tx_done = s->rx_read = 0;
    s->requests = 0;
}

static void i2c_kernel_reset(TC4xI2cState *s)
{
    i2c_abort(s);
    memset(s->reg, 0, sizeof(s->reg));
    REG(s, CLC1) = 3;
    REG(s, FIFOCFG) = 0x22;
    REG(s, ERRIRQSM) = 0xf;
    REG(s, PIRQSM) = 0x7f;
    s->forced = 0;
    s->address = 0;
    i2c_update_irq(s);
}

static void i2c_reset_tick(void *opaque)
{
    TC4xI2cState *s = opaque;

    i2c_kernel_reset(s);
    s->rst[0] &= ~1u;
    s->rst[1] &= ~1u;
    s->rst[2] |= 1 | (s->reset_group_pending << 8);
    s->reset_group_pending = 0;
}

static void i2c_reset_group(void *opaque, int group, int level)
{
    TC4xI2cState *s = opaque;
    uint8_t bit = 1u << group;
    bool rising = level && !(s->reset_group_level & bit);

    s->reset_group_level = (s->reset_group_level & ~bit) | (level ? bit : 0);
    if (rising && (s->rst[0] & (bit << 8))) {
        s->reset_group_pending |= bit;
        i2c_schedule(s);
    }
}

static uint64_t tc4x_i2c_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xI2cState *s = opaque;

    if (offset >= 0x10040 && offset < 0x10058) {
        return s->accen[(offset - 0x10040) / 4];
    }
    switch (offset) {
    case 8: return 0x5705;
    case 0x10000: return s->clc;
    case 0x10008: return 0x00c2c000;
    case 0x1000c: case 0x10010: case 0x10014:
        return s->rst[(offset - 0x1000c) / 4];
    case 0x10020: case 0x10024:
        return s->prot[(offset - 0x10020) / 4];
    case 0x10060: return s->gpctl;
    case CLC1: case RUNCTRL: case FDIVCFG: case FDIVHIGHCFG:
    case ADDRCFG: case FIFOCFG: case MRPSCTRL: case TPSCTRL: case TIMCFG:
    case ERRIRQSM: case ERRIRQSS: case PIRQSM: case PIRQSS: case IMSC:
    case RPSSTAT:
        return REG(s, offset);
    case BUSSTAT:
    {
        uint32_t value = s->owned ? 2 | (s->reading ? 4 : 0) :
                         i2c_bus_busy(s->bus) ? 1 : 0;
        tc4x_timeline_record(TC4X_TL_I2C_BUSSTAT, 0,
            current_cpu ? current_cpu->cpu_index : -1,
            current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
            value, s->state, s->owned, i2c_bus_busy(s->bus));
        return value;
    }
    case FFSSTAT: return s->count;
    case RIS: return i2c_raw(s);
    case MIS: return i2c_raw(s) & REG(s, IMSC);
    case ENDDCTRL: case ERRIRQSC: case PIRQSC: case ICR: case INTRSET:
    case 0x8000:
        return 0;
    case 0xc000: {
        uint32_t data;
        if (!s->reading || !s->count) {
            REG(s, ERRIRQSS) |= 1;
            i2c_update_irq(s);
            return 0;
        }
        data = s->fifo[s->head];
        s->head = (s->head + 1) % 8;
        s->count--;
        s->rx_read += MIN(4 / i2c_stride(s, true),
                         REG(s, MRPSCTRL) - s->rx_read);
        i2c_schedule(s);
        return data;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-i2c: read offset 0x%" HWADDR_PRIx
                      " not implemented\n", offset);
        return 0;
    }
}

static void tc4x_i2c_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    TC4xI2cState *s = opaque;

    switch (offset) {
    case RUNCTRL:
    case ADDRCFG:
    case MRPSCTRL:
    case TPSCTRL:
    case ICR:
    case INTRSET:
        tc4x_timeline_record(TC4X_TL_I2C_REG_WRITE, offset,
            current_cpu ? current_cpu->cpu_index : -1,
            current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
            value, size, s->state, REG(s, PIRQSS));
        break;
    default:
        break;
    }

    if (offset >= 0x10040 && offset < 0x10058) {
        static const uint32_t masks[] = {
            UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
        };
        unsigned index = (offset - 0x10040) / 4;
        s->accen[index] = value & masks[index];
        return;
    }
    switch (offset) {
    case 0x10000:
        s->clc = (value & 9) | ((value & 1) << 1);
        break;
    case 0x1000c:
        s->rst[0] = (s->rst[0] & 1) | (value & 0xf01);
        break;
    case 0x10010:
        s->rst[1] |= value & 1;
        if (value & (1U << 31)) {
            s->rst[2] = 0;
        }
        break;
    case 8: case 0x10008: case 0x10014:
        return;
    case 0x10060:
        s->gpctl = value & 7;
        return;
    case CLC1:
        REG(s, CLC1) = value & 0xff00;
        break;
    case RUNCTRL:
        REG(s, RUNCTRL) = value & 1;
        if (!(value & 1)) {
            i2c_abort(s);
        }
        break;
    case ENDDCTRL:
        if ((value & 2) && s->owned) {
            s->state = STOPPING;
        }
        /* SETRSC keeps ownership; the next TPS starts a repeated START. */
        break;
    case FDIVCFG: case FDIVHIGHCFG:
        REG(s, offset) = value & 0x00ff07ff;
        break;
    case ADDRCFG:
        REG(s, ADDRCFG) = value & 0x003f03ff;
        break;
    case FIFOCFG:
        if (REG(s, RUNCTRL)) {
            if (value & (0x73333 & ~FIFOCFG_CRBC)) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "tc4x-i2c: FIFO configuration write while "
                              "running\n");
            }
        } else {
            REG(s, FIFOCFG) = value & 0x73333 & ~FIFOCFG_CRBC;
        }
        if (value & FIFOCFG_CRBC) {
            /* Writing CRBC clears the current CPU/DMA data request. */
            s->requests = 0;
            i2c_update_irq(s);
        }
        break;
    case TIMCFG:
        REG(s, TIMCFG) = value & 0xff1fcfff;
        break;
    case MRPSCTRL:
        REG(s, MRPSCTRL) = value & 0x3fff;
        break;
    case TPSCTRL:
        if (s->state != IDLE || s->count) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "tc4x-i2c: TPS written during an active packet\n");
            break;
        }
        REG(s, TPSCTRL) = value & 0x3fff;
        if (value & 0x3fff) {
            unsigned cfg = REG(s, FIFOCFG);
            if (!(REG(s, ADDRCFG) & MNS) || REG(s, FDIVHIGHCFG) ||
                ((cfg >> 8) & 3) == 3 || ((cfg >> 12) & 3) == 3) {
                qemu_log_mask(LOG_UNIMP,
                              "tc4x-i2c: unsupported transfer configuration\n");
                break;
            }
            s->state = TRANSMIT;
            s->reading = false;
            s->tx_loaded = s->tx_done = s->rx_read = 0;
            s->head = s->byte_pos = s->rx_pos = 0;
            s->rx_word = 0;
            REG(s, RPSSTAT) = 0;
            i2c_request(s);
        }
        break;
    case ERRIRQSM:
        REG(s, ERRIRQSM) = value & 0xf;
        break;
    case PIRQSM:
        REG(s, PIRQSM) = value & 0x7f;
        break;
    case ERRIRQSC:
        REG(s, ERRIRQSS) &= ~(value & 0xf);
        s->forced &= ~0x10;
        break;
    case PIRQSC:
        REG(s, PIRQSS) &= ~(value & 0x7f);
        s->forced &= ~0x20;
        break;
    case IMSC:
        REG(s, IMSC) = value & 0x3f;
        break;
    case ICR:
        s->requests &= ~(value & 0xf);
        break;
    case INTRSET:
        s->requests |= value & 0xf;
        s->forced |= value & 0x30;
        break;
    case 0x8000:
        if (s->count == 8 || s->state != TRANSMIT ||
            s->tx_loaded == REG(s, TPSCTRL)) {
            REG(s, ERRIRQSS) |= 8;
            break;
        }
        s->fifo[(s->head + s->count) % 8] = value;
        s->count++;
        s->tx_loaded += MIN(4 / i2c_stride(s, false),
                           REG(s, TPSCTRL) - s->tx_loaded);
        break;
    case BUSSTAT: case RPSSTAT: case FFSSTAT: case ERRIRQSS: case PIRQSS:
    case RIS: case MIS: case 0xc000:
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-i2c: write offset 0x%" HWADDR_PRIx
                      " value 0x%" PRIx64 " not implemented\n", offset, value);
        return;
    }
    i2c_update_irq(s);
    i2c_schedule(s);
}

static bool i2c_access_allowed(TC4xI2cState *s, hwaddr off,
                               MemTxAttrs attrs, bool write)
{
    /* Table 1264 deliberately has U reads for the AHB kernel, whereas the
     * FPI wrapper's CLC/ID/reset registers use the read APU. */
    if (off == 0x10020 || off == 0x10024) {
        return !write || !attrs.user;
    }
    if (off >= 0x10040 && off < 0x10058) {
        return !write || (!attrs.user &&
                         tricore_prot_unlocked(s->prot[1], attrs));
    }
    if (off == 0x10060) {
        return !attrs.user && (!write ||
                              tricore_apu_allowed(s->accen, attrs, true));
    }
    if (!write) {
        return off < 0x10000 || tricore_apu_allowed(s->accen, attrs, false);
    }
    if (!tricore_apu_allowed(s->accen, attrs, true)) {
        return false;
    }
    switch (off) {
    case 8: case BUSSTAT: case RPSSTAT: case FFSSTAT:
    case ERRIRQSS: case PIRQSS: case RIS: case MIS: case 0xc000:
    case 0x10008: case 0x10014:
        return false;
    case 0x10000: case 0x1000c: case 0x10010:
        return !attrs.user && tricore_prot_unlocked(s->prot[0], attrs);
    case FDIVCFG: case FDIVHIGHCFG: case ADDRCFG: case TIMCFG:
        return !REG(s, RUNCTRL);
    default:
        return true;
    }
}

static bool i2c_accepts(void *opaque, hwaddr offset, unsigned size,
                         bool write, MemTxAttrs attrs)
{
    /* Preserve the kernel's existing word access model. The FPI wrapper's
     * PROT/APU registers have no word-only marking in table 1264. */
    return size == 4 || offset >= 0x10000;
}

static MemTxResult i2c_read_with_attrs(void *opaque, hwaddr offset,
                                      uint64_t *value, unsigned size,
                                      MemTxAttrs attrs)
{
    TC4xI2cState *s = opaque;
    hwaddr off = offset & ~3ULL;

    if (!i2c_access_allowed(s, off, attrs, false)) {
        return MEMTX_ERROR;
    }
    *value = tc4x_i2c_read(s, off, 4) >> ((offset & 3) * 8);
    return MEMTX_OK;
}

static MemTxResult i2c_write_with_attrs(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size,
                                       MemTxAttrs attrs)
{
    TC4xI2cState *s = opaque;
    hwaddr off = offset & ~3ULL;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;

    if (!i2c_access_allowed(s, off, attrs, true)) {
        return MEMTX_ERROR;
    }
    if (off >= 0x10000) {
        /* Wrapper reads have no FIFO side effects; write-only command strobes
         * are zero, so only strobes from the written lanes are executed. */
        uint32_t old = tc4x_i2c_read(s, off, 4);

        value = (old & ~lanes) | ((value << shift) & lanes);
    }
    if (off == 0x10020 || off == 0x10024) {
        return tricore_prot_write(&s->prot[(off - 0x10020) / 4], value, attrs) ?
               MEMTX_OK : MEMTX_ERROR;
    }
    tc4x_i2c_write(s, off, value, 4);
    return MEMTX_OK;
}

static const MemoryRegionOps tc4x_i2c_ops = {
    .read_with_attrs = i2c_read_with_attrs,
    .write_with_attrs = i2c_write_with_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4,
               .unaligned = false, .accepts = i2c_accepts },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void tc4x_i2c_clock(void *opaque, ClockEvent event)
{
    TC4xI2cState *s = opaque;
    timer_del(s->timer);
    timer_del(s->reset_timer);
    i2c_schedule(s);
}

static void tc4x_i2c_reset(DeviceState *dev)
{
    TC4xI2cState *s = TC4X_I2C(dev);
    timer_del(s->reset_timer);
    s->clc = 3;
    s->gpctl = 0;
    s->reset_group_pending = s->reset_group_level = 0;
    memset(s->rst, 0, sizeof(s->rst));
    memset(s->prot, 0, sizeof(s->prot));
    memset(s->accen, 0, sizeof(s->accen));
    s->accen[0] = 0x10000003;
    s->accen[2] = UINT32_MAX;
    s->accen[3] = 0xff;
    s->accen[4] = s->accen[5] = 0x00ff00ff;
    i2c_kernel_reset(s);
}

static void i2c_init_done(void *opaque, int n, int level)
{
    TC4xI2cState *s = TC4X_I2C(opaque);
    uint32_t *prot[] = { &s->prot[0], &s->prot[1] };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void tc4x_i2c_init(Object *obj)
{
    TC4xI2cState *s = TC4X_I2C(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2c_tick, s);
    s->reset_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2c_reset_tick, s);
    qdev_init_gpio_in_named(DEVICE(obj), i2c_init_done,
                            "init-done", 1);
    qdev_init_gpio_in_named(DEVICE(s), i2c_reset_group, "reset-group", 4);
    s->fi2c = qdev_init_clock_in(DEVICE(s), "fi2c", tc4x_i2c_clock, s,
                               ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &tc4x_i2c_ops, s,
                          TYPE_TC4X_I2C, 0x20000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned i = 0; i < 3; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
}

static void tc4x_i2c_finalize(Object *obj)
{
    timer_free(TC4X_I2C(obj)->timer);
    timer_free(TC4X_I2C(obj)->reset_timer);
}

static void tc4x_i2c_realize(DeviceState *dev, Error **errp)
{
    TC4xI2cState *s = TC4X_I2C(dev);
    s->bus = i2c_init_bus(dev, s->bus_name);
}

static const Property tc4x_i2c_properties[] = {
    DEFINE_PROP_STRING("bus-name", TC4xI2cState, bus_name),
};

static int tc4x_i2c_post_load(void *opaque, int version_id)
{
    TC4xI2cState *s = opaque;
    if (version_id < 2 && (s->rst[2] & 1)) {
        /* Version 1 kept completed requests set until STATCLR. */
        s->rst[0] &= ~1u;
        s->rst[1] &= ~1u;
    }
    if (s->head >= 8 || s->count > 8 || s->byte_pos >= 4 || s->rx_pos >= 4 ||
        s->state > STOPPING || s->tx_loaded > REG(s, TPSCTRL) ||
        s->tx_done > s->tx_loaded || s->rx_read > REG(s, MRPSCTRL) ||
        s->reset_group_pending > 15 || s->reset_group_level > 15 ||
        (timer_pending(s->reset_timer) && !i2c_reset_pending(s))) {
        return -EINVAL;
    }
    i2c_update_irq(s);
    i2c_schedule(s);
    return 0;
}

static int tc4x_i2c_pre_load(void *opaque)
{
    TC4xI2cState *s = opaque;

    timer_del(s->reset_timer);
    s->reset_group_pending = s->reset_group_level = 0;
    return 0;
}

static bool i2c_reset_group_needed(void *opaque)
{
    TC4xI2cState *s = opaque;

    return s->reset_group_pending || s->reset_group_level;
}

static const VMStateDescription vmstate_i2c_reset_group = {
    .name = "tc4x-i2c/reset-group", .version_id = 1, .minimum_version_id = 1,
    .needed = i2c_reset_group_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(reset_group_pending, TC4xI2cState),
        VMSTATE_UINT8(reset_group_level, TC4xI2cState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_tc4x_i2c = {
    .name = TYPE_TC4X_I2C, .version_id = 2, .minimum_version_id = 1,
    .pre_load = tc4x_i2c_pre_load,
    .post_load = tc4x_i2c_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(clc, TC4xI2cState),
        VMSTATE_UINT32_ARRAY(rst, TC4xI2cState, 3),
        VMSTATE_UINT32_ARRAY(prot, TC4xI2cState, 2),
        VMSTATE_UINT32_ARRAY(accen, TC4xI2cState, 6),
        VMSTATE_UINT32(gpctl, TC4xI2cState),
        VMSTATE_UINT32_ARRAY(reg, TC4xI2cState, 0x94 / 4),
        VMSTATE_UINT32_ARRAY(fifo, TC4xI2cState, 8),
        VMSTATE_UINT32(rx_word, TC4xI2cState),
        VMSTATE_UINT16(tx_loaded, TC4xI2cState),
        VMSTATE_UINT16(tx_done, TC4xI2cState),
        VMSTATE_UINT16(rx_read, TC4xI2cState),
        VMSTATE_UINT8(head, TC4xI2cState),
        VMSTATE_UINT8(count, TC4xI2cState),
        VMSTATE_UINT8(byte_pos, TC4xI2cState),
        VMSTATE_UINT8(rx_pos, TC4xI2cState),
        VMSTATE_UINT8(state, TC4xI2cState),
        VMSTATE_UINT8(address, TC4xI2cState),
        VMSTATE_UINT8(requests, TC4xI2cState),
        VMSTATE_UINT8(forced, TC4xI2cState),
        VMSTATE_BOOL(owned, TC4xI2cState),
        VMSTATE_BOOL(reading, TC4xI2cState),
        VMSTATE_BOOL_ARRAY(irq_level, TC4xI2cState, 3),
        VMSTATE_CLOCK(fi2c, TC4xI2cState),
        VMSTATE_TIMER_PTR(timer, TC4xI2cState),
        VMSTATE_TIMER_PTR_V(reset_timer, TC4xI2cState, 2),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_i2c_reset_group, NULL
    },
};

static void tc4x_i2c_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = tc4x_i2c_realize;
    device_class_set_props(dc, tc4x_i2c_properties);
    device_class_set_legacy_reset(dc, tc4x_i2c_reset);
    dc->vmsd = &vmstate_tc4x_i2c;
}

static const TypeInfo tc4x_i2c_info = {
    .name = TYPE_TC4X_I2C, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xI2cState),
    .instance_init = tc4x_i2c_init, .instance_finalize = tc4x_i2c_finalize,
    .class_init = tc4x_i2c_class_init,
};

static void tc4x_i2c_register_types(void)
{
    type_register_static(&tc4x_i2c_info);
}
type_init(tc4x_i2c_register_types)
