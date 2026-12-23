/*
 * QEMU TC4x Clockdevice.
 *
 * Copyright (c) 2026 Infineon Technologies AG
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "hw/core/clock.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/core/sysbus.h"
#include "hw/tricore/tc4x_clock.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"

/*
 * TC4x CCU divider fields are encoded indices, not arithmetic divisors.
 * This is the same lookup table used by the TC4x iLLD (IfxClock): for
 * example, STMDIV=3 means divide by 3 and STMDIV=8 means divide by 8.
 */
static uint32_t tc4x_clock_divisor(uint32_t encoded)
{
    static const uint8_t dividers[16] = {
        1, 1, 2, 3, 4, 5, 6, 6,
        8, 8, 10, 10, 12, 12, 12, 15,
    };

    return dividers[encoded & 0xf];
}

#define UPDATE_DIV_CLK(_clk, _period, _field_reg, _field_name) \
    clock_update(s->_clk, (_period) * tc4x_clock_divisor( \
        FIELD_EX32(s->_field_reg, _field_reg, _field_name)))

static void tc4x_clock_update_sysccu(TC4xClockState *s)
{
    UPDATE_DIV_CLK(fspb, clock_get(s->fsource0), SYSCCUCON0, SPBDIV);
    UPDATE_DIV_CLK(fsri, clock_get(s->fsource0), SYSCCUCON0, SRIDIV);
    if (FIELD_EX32(s->SYSCCUCON0, SYSCCUCON0, LPDIV) != 0) {
        /* In low-power mode the STM clock is fixed to fSYS / 120. */
        clock_update(s->fstm, clock_get(s->fsource0) * 120);
    } else if (FIELD_EX32(s->SYSCCUCON0, SYSCCUCON0, STMDIV) == 0) {
        /* STMDIV=0 disables the STM clock (as specified by IfxClock). */
        clock_update_hz(s->fstm, 0);
    } else {
        UPDATE_DIV_CLK(fstm, clock_get(s->fsource0), SYSCCUCON0, STMDIV);
    }
    UPDATE_DIV_CLK(fsrics, clock_get(s->fsource0), SYSCCUCON0, SRICSDIV);
    if (FIELD_EX32(s->SYSCCUCON0, SYSCCUCON0, LPDIV) != 0) {
        clock_update(s->fgeth, clock_get(s->fsource0) * 120);
    } else if (FIELD_EX32(s->SYSCCUCON1, SYSCCUCON1, GETHDIV) == 0) {
        clock_update_hz(s->fgeth, 0);
    } else {
        UPDATE_DIV_CLK(fgeth, clock_get(s->fsource0), SYSCCUCON1, GETHDIV);
    }
    if (FIELD_EX32(s->SYSCCUCON0, SYSCCUCON0, LPDIV) != 0) {
        clock_update(s->fegtm, clock_get(s->fsource0) * 120);
    } else if (FIELD_EX32(s->SYSCCUCON1, SYSCCUCON1, EGTMDIV) == 0) {
        clock_update_hz(s->fegtm, 0);
    } else {
        UPDATE_DIV_CLK(fegtm, clock_get(s->fsource0), SYSCCUCON1, EGTMDIV);
    }
    if (s->tc4z_mode &&
        FIELD_EX32(s->SYSCCUCON1, SYSCCUCON1, MCANHDIV) == 0) {
        clock_update_hz(s->fmcanh, 0);
    } else {
        UPDATE_DIV_CLK(fmcanh, clock_get(s->fsource0), SYSCCUCON1, MCANHDIV);
    }
    UPDATE_DIV_CLK(fleth, clock_get(s->fsource0), SYSCCUCON1, LETHDIV);
    UPDATE_DIV_CLK(fcanxlh, clock_get(s->fsource0), SYSCCUCON1, CANXLHDIV);
}

static void tc4x_clock_update_perccu(TC4xClockState *s) {
    unsigned qspi_sel = FIELD_EX32(s->PERCCUCON0, PERCCUCON0, CLKSELQSPI);
    if (FIELD_EX32(s->PERCCUCON0, PERCCUCON0, QSPIDIV) == 0 ||
        qspi_sel == 0 || qspi_sel == 3) {
        clock_update_hz(s->fqspi, 0);
    } else if (FIELD_EX32(s->PERCCUCON0, PERCCUCON0, CLKSELQSPI) == 1) {
        UPDATE_DIV_CLK(fqspi, clock_get(s->fsource1), PERCCUCON0, QSPIDIV);
    } else {
        UPDATE_DIV_CLK(fqspi, clock_get(s->fsource2), PERCCUCON0, QSPIDIV);
    }

    unsigned can_sel = FIELD_EX32(s->PERCCUCON0, PERCCUCON0, CLKSELMCAN);
    if (!s->tc4z_mode || (can_sel == 1 &&
        FIELD_EX32(s->PERCCUCON0, PERCCUCON0, MCANDIV) != 0)) {
        UPDATE_DIV_CLK(fmcan, clock_get(s->fsource1), PERCCUCON0, MCANDIV);
    } else if (can_sel == 2) {
        clock_update(s->fmcan, clock_get(s->fosc));
    } else {
        clock_update_hz(s->fmcan, 0);
    }
    UPDATE_DIV_CLK(fasclins, clock_get(s->fsource1), PERCCUCON1, ASCLINSDIV);
    UPDATE_DIV_CLK(fcanxl, clock_get(s->fsource1), PERCCUCON1, CANXLDIV);

    if (FIELD_EX32(s->PERCCUCON0, PERCCUCON0, I2CDIV) == 0) {
        clock_update_hz(s->fi2c, 0);
    } else {
        UPDATE_DIV_CLK(fi2c, clock_get(s->fsource2), PERCCUCON0, I2CDIV);
    }
    UPDATE_DIV_CLK(fasclinf, clock_get(s->fsource2), PERCCUCON1, ASCLINFDIV);
}


static void tc4x_clock_update_freq(TC4xClockState *s)
{
    switch (s->clksels) {
    case TC4X_CLOCK_CLKSEL_PLL:
        if (FIELD_EX32(s->SYSPLLCON0, SYSPLLCON0, PLLPWR) == 1) {
            clock_update(
                s->fsource0,
                clock_get(s->fosc) *
                    (FIELD_EX32(s->SYSPLLCON0, SYSPLLCON0, PDIV) + 1) /
                    (FIELD_EX32(s->SYSPLLCON0, SYSPLLCON0, NDIV) + 1) *
                    (FIELD_EX32(s->SYSPLLCON1, SYSPLLCON1, K2DIV) + 1));
        } else {
            clock_update_hz(s->fsource0, 0);
        }
        break;
    case TC4X_CLOCK_CLKSEL_BACK:
        clock_update_hz(s->fsource0, 100000000);
        break;
    case TC4X_CLOCK_CLKSEL_RAMP:
        if (!FIELD_EX32(s->RAMPCON0, RAMPCON0, PWR)) {
            clock_update_hz(s->fsource0, 0);
        } else {
            clock_update_hz(s->fsource0, s->ramp_frequency);
        }
        break;
    }
    switch (s->clkselp) {
    case TC4X_CLOCK_CLKSEL_PLL:
        if (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, PLLPWR) == 1) {
            clock_update(
                s->fsource1,
                clock_get(s->fosc) *
                    (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, PDIV) + 1) /
                    (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, NDIV) + 1) *
                    (FIELD_EX32(s->PERPLLCON1, PERPLLCON1, K2DIV) + 1));
            clock_update(
                s->fsource2,
                clock_get(s->fosc) *
                    (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, PDIV) + 1) /
                    (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, NDIV) + 1) *
                    (FIELD_EX32(s->PERPLLCON1, PERPLLCON1, K3DIV) + 1));
            clock_update(
                s->fsource3,
                clock_get(s->fosc) *
                    (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, PDIV) + 1) *
                    (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, NDIV) + 1) /
                    (FIELD_EX32(s->PERPLLCON1, PERPLLCON1, K4DIV) + 1));
        } else {
            clock_update_hz(s->fsource1, 0);
            clock_update_hz(s->fsource2, 0);
            clock_update_hz(s->fsource3, 0);
        }
        break;
    case TC4X_CLOCK_CLKSEL_BACK:
        clock_update_hz(s->fsource1, 100000000);
        clock_update_hz(s->fsource2, 100000000);
        clock_update_hz(s->fsource3, 100000000);
        break;
    default:
        break;
    }
}

/* Functional settling delay, not an analog/cycle-accurate PLL model. */
#define APLL_LOCK_DELAY_NS 100000

static void tc4x_clock_update_apll(TC4xClockState *s)
{
    if ((s->APLLCON0 & 1) && clock_get(s->fosc)) {
        uint32_t p = ((s->APLLCON0 >> 16) & 7) + 1;
        uint32_t k = (s->APLLCON1 & 15) + 1;
        uint32_t n = (s->APLLCON2 & 0x7ffff) + 4096;
        clock_update(s->fapll, muldiv64(clock_get(s->fosc), p * k * 4096, n));
    } else {
        clock_update_hz(s->fapll, 0);
    }
}

static void tc4x_clock_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    TC4xClockState *s = (TC4xClockState *)opaque;
    uint32_t id = offset / 4;

    switch (id) {
    case R_OSCCON:
        memcpy((uint8_t *)&s->OSCCON + (offset & 0x3), &value, size);
        s->insel = FIELD_EX32(s->OSCCON, OSCCON, INSEL);
        break;
    case R_OSCMON0:
        memcpy((uint8_t *)&s->OSCMON0 + (offset & 0x3), &value, size);
        break;
    case R_OSCMON1:
        memcpy((uint8_t *)&s->OSCMON1 + (offset & 0x3), &value, size);
        break;
    case R_CCUCON:
        memcpy((uint8_t *)&s->CCUCON + (offset & 0x3), &value, size);
        s->clksels = FIELD_EX32(s->CCUCON, CCUCON, CLKSELS);
        s->clkselp = FIELD_EX32(s->CCUCON, CCUCON, CLKSELP);
        break;
    case R_SYSPLLCON0:
        memcpy((uint8_t *)&s->SYSPLLCON0 + (offset & 0x3), &value, size);
        break;
    case R_SYSPLLCON1:
        memcpy((uint8_t *)&s->SYSPLLCON1 + (offset & 0x3), &value, size);
        break;
    case R_SYSPLLCON2:
        memcpy((uint8_t *)&s->SYSPLLCON2 + (offset & 0x3), &value, size);
        break;
    case R_PERPLLCON0:
        memcpy((uint8_t *)&s->PERPLLCON0 + (offset & 0x3), &value, size);
        break;
    case R_PERPLLCON1:
        memcpy((uint8_t *)&s->PERPLLCON1 + (offset & 0x3), &value, size);
        break;
    case R_PERPLLCON2:
        memcpy((uint8_t *)&s->PERPLLCON2 + (offset & 0x3), &value, size);
        break;
    case R_APLLCON0: {
        uint32_t old = s->APLLCON0;
        memcpy((uint8_t *)&s->APLLCON0 + (offset & 0x3), &value, size);
        if ((s->APLLCON0 & 2) || ((old ^ s->APLLCON0) & 0x70001)) {
            s->apll_lock_deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                    APLL_LOCK_DELAY_NS;
        }
        s->APLLCON0 &= 0x70001; /* RESLD self-clears. */
        break;
    }
    case R_APLLCON1:
        memcpy((uint8_t *)&s->APLLCON1 + (offset & 0x3), &value, size);
        s->APLLCON1 &= 15;
        break;
    case R_APLLCON2: {
        uint32_t old = s->APLLCON2;
        memcpy((uint8_t *)&s->APLLCON2 + (offset & 0x3), &value, size);
        s->APLLCON2 &= 0x7ffff;
        if (old != s->APLLCON2) {
            s->apll_lock_deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                    APLL_LOCK_DELAY_NS;
        }
        break;
    }
    case R_RAMPCON0: {
        uint32_t old = s->RAMPCON0;
        memcpy((uint8_t *)&s->RAMPCON0 + (offset & 0x3), &value, size);
        unsigned cmd = FIELD_EX32(s->RAMPCON0, RAMPCON0, CMD);
        bool powered = FIELD_EX32(s->RAMPCON0, RAMPCON0, PWR);

        /* Functional endpoints: no analog ramp profile is modeled. */
        if (powered && !FIELD_EX32(old, RAMPCON0, PWR)) {
            s->ramp_frequency = 100000000;
        }
        if (powered && cmd == 1) {
            s->ramp_frequency =
                FIELD_EX32(s->RAMPCON0, RAMPCON0, UFL) * 1000000;
        } else if (powered && (cmd == 2 || cmd == 4)) {
            s->ramp_frequency = 100000000;
        }
        s->rampfstat = s->ramp_frequency == 100000000 ?
            TC4X_CLOCK_RAMP_FSTAT_AT_BASE :
            s->ramp_frequency ==
                FIELD_EX32(s->RAMPCON0, RAMPCON0, UFL) * 1000000 ?
            TC4X_CLOCK_RAMP_FSTAT_AT_TOP : TC4X_CLOCK_RAMP_FSTAT_IN_BET;
        s->RAMPCON0 &= ~R_RAMPCON0_CMD_MASK;
        break;
    }
    case R_RAMPMON:
        memcpy((uint8_t *)&s->RAMPMON + (offset & 3), &value, size);
        /* The supplied TC4Z Bootloader writes 0x10200000 and verifies all
         * bits at a0024ade / a00256cc. Its bit 21 is reserved in the local
         * iLLD v2.4 headers. Preserve that configuration bit for this device
         * profile; its analog meaning is not modeled. RESFLLLD self-clears.
         */
        s->RAMPMON &= R_RAMPMON_FLLLDEN_MASK |
                      (s->tc4z_mode ? (1U << 21) : 0);
        if (s->RAMPMON & (1U << 21)) {
            qemu_log_mask(LOG_UNIMP, "tc4z-clock: RAMPMON bit 21 readback "
                          "preserved; hardware function not modeled\n");
        }
        break;
    case R_CCUMON:
        memcpy((uint8_t *)&s->CCUMON + (offset & 3), &value, size);
        s->CCUMON &= 0xcfffcfff;
        if (s->CCUMON & 0xffff0000) {
            qemu_log_mask(LOG_UNIMP, "tc4x-clock: safety monitor test injection "
                          "is not implemented\n");
        }
        break;
    case R_SYSCCUCON0:
        memcpy((uint8_t *)&s->SYSCCUCON0 + (offset & 0x3), &value, size);
        break;
    case R_SYSCCUCON1:
        memcpy((uint8_t *)&s->SYSCCUCON1 + (offset & 0x3), &value, size);
        break;
    case R_PERCCUCON0:
        memcpy((uint8_t *)&s->PERCCUCON0 + (offset & 0x3), &value, size);
        break;
    case R_PERCCUCON1:
        memcpy((uint8_t *)&s->PERCCUCON1 + (offset & 0x3), &value, size);
        break;
    default:
        break;
    }

    tc4x_clock_update_freq(s);
    tc4x_clock_update_sysccu(s);
    tc4x_clock_update_perccu(s);
    tc4x_clock_update_apll(s);
}

static uint64_t tc4x_clock_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xClockState *s = (TC4xClockState *)opaque;
    uint32_t id = offset / 4;
    uint32_t value = 0, temp = 0;

    switch (id) {
    case R_ID:
        value = 0x00EEC013;
        break;
    case R_OSCCON:
        memcpy(&value, (uint8_t *)&s->OSCCON + (offset & 0x3), size);
        break;
    case R_OSCMON0:
        memcpy(&value, (uint8_t *)&s->OSCMON0 + (offset & 0x3), size);
        break;
    case R_OSCMON1:
        memcpy(&value, (uint8_t *)&s->OSCMON1 + (offset & 0x3), size);
        break;
    case R_SYSPLLCON0:
        memcpy(&value, (uint8_t *)&s->SYSPLLCON0 + (offset & 0x3), size);
        break;
    case R_SYSPLLCON1:
        memcpy(&value, (uint8_t *)&s->SYSPLLCON1 + (offset & 0x3), size);
        break;
    case R_SYSPLLCON2:
        memcpy(&value, (uint8_t *)&s->SYSPLLCON2 + (offset & 0x3), size);
        break;
    case R_SYSPLLSTAT:
        if (FIELD_EX32(s->SYSPLLCON0, SYSPLLCON0, PLLPWR) == 1 &&
            clock_get(s->fosc) != 0) {
            temp = R_SYSPLLSTAT_PLLLOCK_MASK | R_SYSPLLCON0_PLLPWR_MASK;
        }
        memcpy(&value, (uint8_t *)&temp + (offset & 0x3), size);
        break;
    case R_PERPLLCON0:
        memcpy(&value, (uint8_t *)&s->PERPLLCON0 + (offset & 0x3), size);
        break;
    case R_PERPLLCON1:
        memcpy(&value, (uint8_t *)&s->PERPLLCON1 + (offset & 0x3), size);
        break;
    case R_PERPLLCON2:
        memcpy(&value, (uint8_t *)&s->PERPLLCON2 + (offset & 0x3), size);
        break;
    case R_PERPLLSTAT:
        if (FIELD_EX32(s->PERPLLCON0, PERPLLCON0, PLLPWR) == 1 &&
            clock_get(s->fosc) != 0) {
            temp = R_PERPLLSTAT_PLLLOCK_MASK | R_PERPLLCON0_PLLPWR_MASK;
        }
        memcpy(&value, (uint8_t *)&temp + (offset & 0x3), size);
        break;
    case R_APLLCON0:
        memcpy(&value, (uint8_t *)&s->APLLCON0 + (offset & 0x3), size);
        break;
    case R_APLLCON1:
        memcpy(&value, (uint8_t *)&s->APLLCON1 + (offset & 0x3), size);
        break;
    case R_APLLCON2:
        memcpy(&value, (uint8_t *)&s->APLLCON2 + (offset & 0x3), size);
        break;
    case R_APLLSTAT:
        if ((s->APLLCON0 & 1) && clock_get(s->fosc)) {
            temp = 1;
            if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->apll_lock_deadline) {
                temp |= 2;
            }
        }
        memcpy(&value, (uint8_t *)&temp + (offset & 0x3), size);
        break;
    case R_CCUCON:
        temp = FIELD_DP32(0, CCUCON, CLKSELS, s->clksels) |
               FIELD_DP32(0, CCUCON, CLKSELP, s->clkselp) |
               (s->CCUCON & (1U << 24));
        memcpy(&value, (uint8_t *)&temp + (offset & 0x3), size);
        break;
    case R_CCUSTAT:
        temp = FIELD_DP32(0, CCUSTAT, CLKSELS, s->clksels) |
               FIELD_DP32(0, CCUSTAT, CLKSELP, s->clkselp) |
               FIELD_DP32(0, CCUSTAT, LCK, 0) |
               (s->CCUCON & (1U << 24));
        memcpy(&value, (uint8_t *)&temp + (offset & 0x3), size);
        break;
    case R_RAMPCON0:
        memcpy(&value, (uint8_t *)&s->RAMPCON0 + (offset & 0x3), size);
        break;
    case R_SYSCCUCON0:
        memcpy(&value, (uint8_t *)&s->SYSCCUCON0 + (offset & 0x3), size);
        break;
    case R_SYSCCUCON1:
        memcpy(&value, (uint8_t *)&s->SYSCCUCON1 + (offset & 0x3), size);
        break;
    case R_PERCCUCON0:
        memcpy(&value, (uint8_t *)&s->PERCCUCON0 + (offset & 0x3), size);
        break;
    case R_PERCCUCON1:
        memcpy(&value, (uint8_t *)&s->PERCCUCON1 + (offset & 0x3), size);
        break;
    case R_RAMPSTAT:
        temp = (FIELD_EX32(s->RAMPCON0, RAMPCON0, PWR) ?
                    R_RAMPSTAT_FLLLOCK_MASK : 0) |
               FIELD_DP32(0, RAMPSTAT, ACTIVE,
                          FIELD_EX32(s->RAMPCON0, RAMPCON0, PWR)) |
               FIELD_DP32(0, RAMPSTAT, FSTAT, s->rampfstat);
        memcpy(&value, (uint8_t *)&temp + (offset & 0x3), size);
        break;
    case R_RAMPMON:
        memcpy(&value, (uint8_t *)&s->RAMPMON + (offset & 3), size);
        break;
    case R_CCUMON:
        memcpy(&value, (uint8_t *)&s->CCUMON + (offset & 3), size);
        break;
    default:
        break;
    }

    return value;
}

static void tc4x_clock_protection_reset(TC4xClockState *s)
{
    static const uint32_t defaults[2][6] = {
        { 0x10000003, 0, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff },
        { 0x1000, 0, 0x1000, 0, 0x00ff00ff, 0x00ff00ff },
    };

    s->prot[0] = s->prot[1] = 0;
    s->prot[2] = 0x4c000000;
    memcpy(s->apu, defaults, sizeof(s->apu));
}

static bool tc4x_clock_is_prot(hwaddr off)
{
    return off == 0x20 || off == 0x24 || off == 0x28;
}

static bool tc4x_clock_is_apu(hwaddr off)
{
    return off >= 0x40 && off < 0x78 && (off & 0x1f) < 0x18;
}

static bool tc4x_clock_access(TC4xClockState *s, hwaddr off,
                              MemTxAttrs attrs, bool write)
{
    /* TC4Dx UM Tables 1294/1295. Protection-register reads are outside
     * their own APU, while configuration writes use the SE/CSE owner. */
    if (tc4x_clock_is_prot(off)) {
        return !write || !attrs.user;
    }
    if (tc4x_clock_is_apu(off)) {
        return !write || (!attrs.user && tricore_prot_unlocked(
                          s->prot[off < 0x60 ? 1 : 2], attrs));
    }
    switch (off) {
    case 0x8: case 0x20c: case 0x30c: case 0x38c: case 0x404:
    case 0x50c: case 0x518:
        return !write && tricore_apu_allowed(s->apu[0], attrs, false);
    case 0x100: case 0x200: case 0x300: case 0x304: case 0x308:
    case 0x340: case 0x380: case 0x384: case 0x388: case 0x3a0:
    case 0x400: case 0x410: case 0x414: case 0x420: case 0x424:
    case 0x430: case 0x434: case 0x500: case 0x504: case 0x508: case 0x510:
        return tricore_apu_allowed(s->apu[0], attrs, write) &&
               (!write || (!attrs.user && tricore_prot_unlocked(s->prot[0], attrs)));
    default:
        /* The public TC4Dx table does not specify TC4Z's APLL extension.
         * Preserve its existing behavior until derivative rules are known. */
        return true;
    }
}

static MemTxResult tc4x_clock_read_attrs(void *opaque, hwaddr offset,
                                        uint64_t *value, unsigned size,
                                        MemTxAttrs attrs)
{
    TC4xClockState *s = opaque;
    hwaddr off = offset & ~3ULL;

    if (s->tc4z_mode) {
        if (!tc4x_clock_access(s, off, attrs, false)) {
            return MEMTX_ERROR;
        }
        if (tc4x_clock_is_prot(off)) {
            *value = s->prot[(off - 0x20) / 4] >> ((offset & 3) * 8);
            return MEMTX_OK;
        }
        if (tc4x_clock_is_apu(off)) {
            *value = s->apu[(off - 0x40) / 0x20][(off & 0x1f) / 4] >>
                     ((offset & 3) * 8);
            return MEMTX_OK;
        }
        if (off == 8) {
            *value = 0x00eec013U >> ((offset & 3) * 8);
            return MEMTX_OK;
        }
    }
    *value = tc4x_clock_read(opaque, offset, size);
    return MEMTX_OK;
}

static MemTxResult tc4x_clock_write_attrs(void *opaque, hwaddr offset,
                                         uint64_t value, unsigned size,
                                         MemTxAttrs attrs)
{
    TC4xClockState *s = opaque;
    hwaddr off = offset & ~3ULL;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;

    if (s->tc4z_mode) {
        if (!tc4x_clock_access(s, off, attrs, true)) {
            return MEMTX_ERROR;
        }
        if (tc4x_clock_is_prot(off)) {
            uint32_t *prot = &s->prot[(off - 0x20) / 4];
            uint32_t merged = (*prot & ~lanes) | ((value << shift) & lanes);

            return tricore_prot_write(prot, merged, attrs) ? MEMTX_OK : MEMTX_ERROR;
        }
        if (tc4x_clock_is_apu(off)) {
            static const uint32_t masks[] = {
                UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
            };
            unsigned index = (off & 0x1f) / 4;
            uint32_t *reg = &s->apu[(off - 0x40) / 0x20][index];
            uint32_t mask = lanes & masks[index];

            *reg = (*reg & ~mask) | ((value << shift) & mask);
            return MEMTX_OK;
        }
    }
    tc4x_clock_write(opaque, offset, value, size);
    return MEMTX_OK;
}

static void tc4x_clock_reset(Object *obj, ResetType type)
{
    TC4xClockState *s = TC4X_CLOCK(obj);

    /* PROT/APU are Application-domain even though the clocks survive. */
    tc4x_clock_protection_reset(s);
    if (s->application_reset) {
        return;
    }
    s->insel = TC4X_CLOCK_INSEL_OSC;
    s->clksels = TC4X_CLOCK_CLKSEL_BACK;
    s->clkselp = TC4X_CLOCK_CLKSEL_BACK;
    s->rampfstat = TC4X_CLOCK_RAMP_FSTAT_AT_BASE;

    s->OSCCON = 0x01000723;
    s->OSCMON0 = 0;
    s->OSCMON1 = 0;

    s->RAMPCON0 = 0x00000190;
    s->RAMPMON = s->CCUMON = 0;
    s->ramp_frequency = 100000000;

    s->SYSPLLCON0 = 0;
    s->SYSPLLCON1 = 0x0000070F;
    s->SYSPLLCON2 = 0;

    s->PERPLLCON0 = 0;
    s->PERPLLCON1 = 0x0007070F;
    s->PERPLLCON2 = 0;
    s->APLLCON0 = s->APLLCON1 = s->APLLCON2 = 0;
    s->apll_lock_deadline = 0;
    s->CCUCON = 0x00010001;

    s->SYSCCUCON0 = 0x02111102;
    s->SYSCCUCON1 = 0x02420004;
    s->PERCCUCON0 = 0x53101015;
    s->PERCCUCON1 = 0x15511201;
    if (s->fsource0) {
        tc4x_clock_update_freq(s);
        tc4x_clock_update_sysccu(s);
        tc4x_clock_update_perccu(s);
        tc4x_clock_update_apll(s);
    }
}

static const MemoryRegionOps tc4x_clock_ops = {
    .read_with_attrs = tc4x_clock_read_attrs,
    .write_with_attrs = tc4x_clock_write_attrs,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4, },
    .endianness = DEVICE_LITTLE_ENDIAN
};

static void tc4x_clock_application_reset(void *opaque, int n, int level)
{
    TC4X_CLOCK(opaque)->application_reset = !!level;
}

static void clock_init_done(void *opaque, int n, int level)
{
    TC4xClockState *s = TC4X_CLOCK(opaque);
    uint32_t *prot[] = { &s->prot[0], &s->prot[1] };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void tc4x_clock_init(Object *obj)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    TC4xClockState *s = TC4X_CLOCK(obj);

    qdev_init_gpio_in_named(DEVICE(obj), clock_init_done,
                            "init-done", 1);
    qdev_init_gpio_in_named(DEVICE(s), tc4x_clock_application_reset,
                            "application-reset", 1);
    tc4x_clock_reset(OBJECT(s), RESET_TYPE_COLD);

    /* map memory */
    memory_region_init_io(&s->iomem, OBJECT(s), &tc4x_clock_ops, s,
                          "tc4x-clock", 0x1000);

    s->fsource0 = clock_new(OBJECT(s), "fsource0");
    s->fsource1 = clock_new(OBJECT(s), "fsource1");
    s->fsource2 = clock_new(OBJECT(s), "fsource2");
    s->fsource3 = clock_new(OBJECT(s), "fsource3");
    s->fosc = qdev_init_clock_in(DEVICE(s), "fosc", NULL, NULL, 0);
    s->fspb = qdev_init_clock_out(DEVICE(s), "fspb");
    s->fsri = qdev_init_clock_out(DEVICE(s), "fsri");
    s->fstm = qdev_init_clock_out(DEVICE(s), "fstm");
    s->fsrics = qdev_init_clock_out(DEVICE(s), "fsrics");
    s->fgeth = qdev_init_clock_out(DEVICE(s), "fgeth");
    s->fegtm = qdev_init_clock_out(DEVICE(s), "fegtm");
    s->fmcanh = qdev_init_clock_out(DEVICE(s), "fmcanh");
    s->fleth = qdev_init_clock_out(DEVICE(s), "fleth");
    s->fcanxlh = qdev_init_clock_out(DEVICE(s), "fcanxlh");
    s->fmcan = qdev_init_clock_out(DEVICE(s), "fmcan");
    s->fqspi = qdev_init_clock_out(DEVICE(s), "fqspi");
    s->fi2c = qdev_init_clock_out(DEVICE(s), "fi2c");
    s->fasclinf = qdev_init_clock_out(DEVICE(s), "fasclinf");
    s->fasclins = qdev_init_clock_out(DEVICE(s), "fasclins");
    s->fcanxl = qdev_init_clock_out(DEVICE(s), "fcanxl");
    s->fapll = qdev_init_clock_out(DEVICE(s), "fapll");

    sysbus_init_mmio(sbd, &s->iomem);
}

static void tc4x_clock_realize(DeviceState *dev, Error **errp)
{
    TC4xClockState *s = TC4X_CLOCK(dev);

    if (!clock_has_source(s->fosc)) {
        error_setg(errp, "tc4x_clock: fosc must be connected");
        return;
    }

    tc4x_clock_update_freq(s);
    tc4x_clock_update_sysccu(s);
    tc4x_clock_update_perccu(s);
    tc4x_clock_update_apll(s);
}

static int tc4x_clock_post_load(void *opaque, int version_id)
{
    TC4xClockState *s = opaque;
    if (version_id < 2) {
        s->ramp_frequency = s->rampfstat == TC4X_CLOCK_RAMP_FSTAT_AT_TOP ?
            FIELD_EX32(s->RAMPCON0, RAMPCON0, UFL) * 1000000 : 100000000;
    }
    tc4x_clock_update_freq(s);
    tc4x_clock_update_sysccu(s);
    tc4x_clock_update_perccu(s);
    tc4x_clock_update_apll(s);
    return 0;
}

static int tc4x_clock_pre_load(void *opaque)
{
    TC4X_CLOCK(opaque)->application_reset = false;
    tc4x_clock_protection_reset(TC4X_CLOCK(opaque));
    return 0;
}

static bool tc4x_clock_reset_needed(void *opaque)
{
    return TC4X_CLOCK(opaque)->application_reset;
}

static const VMStateDescription vmstate_tc4x_clock_reset = {
    .name = "tc4x-clock/reset-input", .version_id = 1, .minimum_version_id = 1,
    .needed = tc4x_clock_reset_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(application_reset, TC4xClockState),
        VMSTATE_END_OF_LIST()
    },
};

static bool tc4x_clock_protection_needed(void *opaque)
{
    return TC4X_CLOCK(opaque)->tc4z_mode;
}

static const VMStateDescription vmstate_tc4x_clock_protection = {
    .name = "tc4x-clock/protection", .version_id = 1, .minimum_version_id = 1,
    .needed = tc4x_clock_protection_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(prot, TC4xClockState, 3),
        VMSTATE_UINT32_2DARRAY(apu, TC4xClockState, 2, 6),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_tc4x_clock = {
    .name = "tc4x-clock",
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_load = tc4x_clock_pre_load,
    .post_load = tc4x_clock_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(insel, TC4xClockState),
        VMSTATE_UINT32(clksels, TC4xClockState),
        VMSTATE_UINT32(clkselp, TC4xClockState),
        VMSTATE_UINT32(rampfstat, TC4xClockState),
        VMSTATE_UINT32(OSCCON, TC4xClockState),
        VMSTATE_UINT32(OSCMON0, TC4xClockState),
        VMSTATE_UINT32(OSCMON1, TC4xClockState),
        VMSTATE_UINT32(CCUCON, TC4xClockState),
        VMSTATE_UINT32(SYSPLLCON0, TC4xClockState),
        VMSTATE_UINT32(SYSPLLCON1, TC4xClockState),
        VMSTATE_UINT32(SYSPLLCON2, TC4xClockState),
        VMSTATE_UINT32(PERPLLCON0, TC4xClockState),
        VMSTATE_UINT32(PERPLLCON1, TC4xClockState),
        VMSTATE_UINT32(PERPLLCON2, TC4xClockState),
        VMSTATE_UINT32(RAMPCON0, TC4xClockState),
        VMSTATE_UINT32(SYSCCUCON0, TC4xClockState),
        VMSTATE_UINT32(SYSCCUCON1, TC4xClockState),
        VMSTATE_UINT32(PERCCUCON0, TC4xClockState),
        VMSTATE_UINT32(PERCCUCON1, TC4xClockState),
        VMSTATE_UINT32_V(APLLCON0, TC4xClockState, 2),
        VMSTATE_UINT32_V(APLLCON1, TC4xClockState, 2),
        VMSTATE_UINT32_V(APLLCON2, TC4xClockState, 2),
        VMSTATE_INT64_V(apll_lock_deadline, TC4xClockState, 2),
        VMSTATE_UINT32_V(RAMPMON, TC4xClockState, 2),
        VMSTATE_UINT32_V(CCUMON, TC4xClockState, 2),
        VMSTATE_UINT32_V(ramp_frequency, TC4xClockState, 2),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_tc4x_clock_reset, &vmstate_tc4x_clock_protection, NULL
    },
};

static const Property tc4x_clock_properties[] = {
    DEFINE_PROP_BOOL("tc4z-mode", TC4xClockState, tc4z_mode, false),
};

static void tc4x_clock_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = tc4x_clock_reset;
    dc->realize = tc4x_clock_realize;
    dc->vmsd = &vmstate_tc4x_clock;
    device_class_set_props(dc, tc4x_clock_properties);
}

static const TypeInfo tc4x_clock_info = {
    .name = TYPE_TC4X_CLOCK,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xClockState),
    .instance_init = tc4x_clock_init,
    .class_init = tc4x_clock_class_init,
};

static void tc4x_clock_register_types(void)
{
    type_register_static(&tc4x_clock_info);
}

type_init(tc4x_clock_register_types)
