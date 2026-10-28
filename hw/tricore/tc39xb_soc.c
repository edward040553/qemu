/*
 * Infineon tc39x SoC System emulation.
 *
 * Copyright (c) 2020 Andreas Konopik <andreas.konopik@efs-auto.de>
 * Copyright (c) 2020 David Brenken <david.brenken@efs-auto.de>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "qemu/units.h"
#include "hw/core/clock.h"
#include "hw/core/qdev-clock.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/cpus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/gpio/tricore_port.h"
#include "qemu/log.h"

#include "hw/tricore/tc39xb_soc.h"


const MemmapEntry tc39xb_soc_memmap[] = {
    [TC39XB_DSPR5]     = { 0x10000000,              96 * KiB },
    [TC39XB_DCACHE5]   = { 0x10018000,             16 * KiB },
    [TC39XB_DTAG5]     = { 0x100C0000,              6 * KiB },
    [TC39XB_PSPR5]     = { 0x10100000,             64 * KiB },
    [TC39XB_PCACHE5]   = { 0x10108000,             32 * KiB },
    [TC39XB_PTAG5]     = { 0x101C0000,             12 * KiB },

    [TC39XB_DSPR4]     = { 0x30000000,              96 * KiB },
    [TC39XB_DCACHE4]   = { 0x30018000,             16 * KiB },
    [TC39XB_DTAG4]     = { 0x300C0000,              6 * KiB },
    [TC39XB_PSPR4]     = { 0x30100000,             64 * KiB },
    [TC39XB_PCACHE4]   = { 0x30108000,             32 * KiB },
    [TC39XB_PTAG4]     = { 0x301C0000,             12 * KiB },

    [TC39XB_DSPR3]     = { 0x40000000,              96 * KiB },
    [TC39XB_DCACHE3]   = { 0x40018000,             16 * KiB },
    [TC39XB_DTAG3]     = { 0x400C0000,              6 * KiB },
    [TC39XB_PSPR3]     = { 0x40100000,             64 * KiB },
    [TC39XB_PCACHE3]   = { 0x40108000,             32 * KiB },
    [TC39XB_PTAG3]     = { 0x401C0000,             12 * KiB },

    [TC39XB_DSPR2]     = { 0x50000000,              96 * KiB },
    [TC39XB_DCACHE2]   = { 0x5001E000,             16 * KiB },
    [TC39XB_DTAG2]     = { 0x500C0000,              6 * KiB },
    [TC39XB_PSPR2]     = { 0x50100000,             64 * KiB },
    [TC39XB_PCACHE2]   = { 0x50108000,             32 * KiB },
    [TC39XB_PTAG2]     = { 0x501C0000,             12 * KiB },

    [TC39XB_DSPR1]     = { 0x60000000,             240 * KiB },
    [TC39XB_DCACHE1]   = { 0x6001E000,             16 * KiB },
    [TC39XB_DTAG1]     = { 0x600C0000,              6 * KiB },
    [TC39XB_PSPR1]     = { 0x60100000,             64 * KiB },
    [TC39XB_PCACHE1]   = { 0x60108000,             32 * KiB },
    [TC39XB_PTAG1]     = { 0x601C0000,             12 * KiB },

    [TC39XB_DSPR0]     = { 0x70000000,             240 * KiB },
    [TC39XB_DCACHE0]   = { 0x7001E000,             16 * KiB },
    [TC39XB_DTAG0]     = { 0x700C0000,              6 * KiB },
    [TC39XB_PSPR0]     = { 0x70100000,             64 * KiB },
    [TC39XB_PCACHE0]   = { 0x70108000,             32 * KiB },
    [TC39XB_PTAG0]     = { 0x701C0000,             12 * KiB },

    [TC39XB_PFLASH0_C] = { 0x80000000,              3 * MiB },
    [TC39XB_PFLASH1_C] = { 0x80300000,              3 * MiB },
    [TC39XB_PFLASH2_C] = { 0x80600000,              3 * MiB },
    [TC39XB_PFLASH3_C] = { 0x80900000,              3 * MiB },
    [TC39XB_PFLASH4_C] = { 0x80C00000,              3 * MiB },
    [TC39XB_PFLASH5_C] = { 0x80F00000,              1 * MiB },

    [TC39XB_OLDA_C]    = { 0x8FE00000,            512 * KiB },
    [TC39XB_BROM_C]    = { 0x8FFF0000,             64 * KiB },

    [TC39XB_DLMU0_C]   = { 0x90000000,             64 * KiB },
    [TC39XB_DLMU1_C]   = { 0x90010000,             64 * KiB },
    [TC39XB_DLMU2_C]   = { 0x90020000,             64 * KiB },
    [TC39XB_DLMU3_C]   = { 0x90030000,             64 * KiB },
    [TC39XB_LMU0_C]    = { 0x90040000,            256 * KiB },
    [TC39XB_LMU1_C]    = { 0x90080000,            256 * KiB },
    [TC39XB_LMU2_C]    = { 0x900c0000,            256 * KiB },
    [TC39XB_DLMU4_C]   = { 0x90100000,             64 * KiB },
    [TC39XB_DLMU5_C]   = { 0x90110000,             64 * KiB },
    [TC39XB_EMEM]      = { 0x99000000,              4 * MiB },

    [TC39XB_PFLASH0_U] = { 0xA0000000,                  0x0 },
    [TC39XB_PFLASH1_U] = { 0xA0300000,                  0x0 },
    [TC39XB_PFLASH2_U] = { 0xA0600000,                  0x0 },
    [TC39XB_PFLASH3_U] = { 0xA0900000,                  0x0 },
    [TC39XB_PFLASH4_U] = { 0xA0C00000,                  0x0 },
    [TC39XB_PFLASH5_U] = { 0xA0F00000,                  0x0 },

    [TC39XB_DFLASH0]   = { 0xAF000000,              1 * MiB },
    [TC39XB_DFLASH1]   = { 0xAFC00000,            128 * KiB },

    [TC39XB_OLDA_U]    = { 0xAFE00000,                  0x0 },
    [TC39XB_BROM_U]    = { 0xAFFF0000,                  0x0 },

    [TC39XB_DLMU0_U]   = { 0xB0000000,                  0x0 },
    [TC39XB_DLMU1_U]   = { 0xB0010000,                  0x0 },
    [TC39XB_DLMU2_U]   = { 0xB0020000,                  0x0 },
    [TC39XB_DLMU3_U]   = { 0xB0030000,                  0x0 },
    [TC39XB_LMU0_U]    = { 0xB0040000,                  0x0 },
    [TC39XB_LMU1_U]    = { 0xB0080000,                  0x0 },
    [TC39XB_LMU2_U]    = { 0xB00C0000,                  0x0 },
    [TC39XB_DLMU4_U]   = { 0xB0100000,                  0x0 },
    [TC39XB_DLMU5_U]   = { 0xB0110000,                  0x0 },


    [TC39XB_PSPRX]     = { 0xC0000000,                  0x0 },
    [TC39XB_DSPRX]     = { 0xD0000000,                  0x0 },

    [TC39XB_SFR]       = { 0xF0000000,                  0x0 },
    [TC39XB_STM]       = { 0xF0001000,                  0x0 },
    [TC39XB_ASCLIN]    = { 0xF0000600,                  0x0 },
    [TC39XB_SCU]       = { 0xF0036000,                  0x0 },
    [TC39XB_IRBUS]     = { 0xF0037000,                  0x0 },
};

/*
 * Initialize the auxiliary ROM region @mr and map it into
 * the memory map at @base.
 */
static void make_rom(MemoryRegion *mr, const char *name,
                     hwaddr base, hwaddr size)
{
    memory_region_init_rom(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion(get_system_memory(), base, mr);
}

/*
 * Initialize the auxiliary RAM region @mr and map it into
 * the memory map at @base.
 */
static void make_ram(MemoryRegion *mr, const char *name,
                     hwaddr base, hwaddr size)
{
    memory_region_init_ram(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion(get_system_memory(), base, mr);
}

/*
 * Create an alias of an entire original MemoryRegion @orig
 * located at @base in the memory map.
 */
static void make_alias(MemoryRegion *mr, const char *name,
                           MemoryRegion *orig, hwaddr base)
{
    memory_region_init_alias(mr, NULL, name, orig, 0,
                             memory_region_size(orig));
    memory_region_add_subregion(get_system_memory(), base, mr);
}


static void tc39x_soc_init_memory_mapping(DeviceState *dev_soc)
{
    TC39XBSoCState *s = TC39XB_SOC(dev_soc);
    TC39XBSoCClass *sc = TC39XB_SOC_GET_CLASS(s);

    /* shortcuts to clean up code */
    const MemmapEntry *map = sc->memmap;
    TC39XBSoCCPUMemState *c0 = &s->cpu_mem[0];
    TC39XBSoCCPUMemState *c1 = &s->cpu_mem[1];
    TC39XBSoCCPUMemState *c2 = &s->cpu_mem[2];
    TC39XBSoCCPUMemState *c3 = &s->cpu_mem[3];
    TC39XBSoCCPUMemState *c4 = &s->cpu_mem[4];
    TC39XBSoCCPUMemState *c5 = &s->cpu_mem[5];
    TC39XBSoCFlashMemState *f = &s->flashmem;

    make_ram(&c0->dspr, "CPU0.DSPR", map[TC39XB_DSPR0].base, map[TC39XB_DSPR0].size);
    make_ram(&c0->pspr, "CPU0.PSPR", map[TC39XB_PSPR0].base, map[TC39XB_PSPR0].size);
    make_ram(&c1->dspr, "CPU1.DSPR", map[TC39XB_DSPR1].base, map[TC39XB_DSPR1].size);
    make_ram(&c1->pspr, "CPU1.PSPR", map[TC39XB_PSPR1].base, map[TC39XB_PSPR1].size);
    make_ram(&c2->dspr, "CPU2.DSPR", map[TC39XB_DSPR2].base, map[TC39XB_DSPR2].size);
    make_ram(&c2->pspr, "CPU2.PSPR", map[TC39XB_PSPR2].base, map[TC39XB_PSPR2].size);
    make_ram(&c3->dspr, "CPU3.DSPR", map[TC39XB_DSPR3].base, map[TC39XB_DSPR3].size);
    make_ram(&c3->pspr, "CPU3.PSPR", map[TC39XB_PSPR3].base, map[TC39XB_PSPR3].size);
    make_ram(&c4->dspr, "CPU4.DSPR", map[TC39XB_DSPR4].base, map[TC39XB_DSPR4].size);
    make_ram(&c4->pspr, "CPU4.PSPR", map[TC39XB_PSPR4].base, map[TC39XB_PSPR4].size);
    make_ram(&c5->dspr, "CPU5.DSPR", map[TC39XB_DSPR5].base, map[TC39XB_DSPR5].size);
    make_ram(&c5->pspr, "CPU5.PSPR", map[TC39XB_PSPR5].base, map[TC39XB_PSPR5].size);

    /*
     * The system address space uses CPU0's local memory aliases.
     * Each secondary CPU receives its own local view below.
     */
    make_alias(&s->psprX, "LOCAL.PSPR", &c0->pspr, map[TC39XB_PSPRX].base);
    make_alias(&s->dsprX, "LOCAL.DSPR", &c0->dspr, map[TC39XB_DSPRX].base);

    make_ram(&c0->pflash_c, "PF0", map[TC39XB_PFLASH0_C].base, map[TC39XB_PFLASH0_C].size);
    make_ram(&c1->pflash_c, "PF1", map[TC39XB_PFLASH1_C].base, map[TC39XB_PFLASH1_C].size);
    make_ram(&c2->pflash_c, "PF2", map[TC39XB_PFLASH2_C].base, map[TC39XB_PFLASH2_C].size);
    make_ram(&c3->pflash_c, "PF3", map[TC39XB_PFLASH3_C].base, map[TC39XB_PFLASH3_C].size);
    make_ram(&c4->pflash_c, "PF4", map[TC39XB_PFLASH4_C].base, map[TC39XB_PFLASH4_C].size);
    make_ram(&c5->pflash_c, "PF5", map[TC39XB_PFLASH5_C].base, map[TC39XB_PFLASH5_C].size);

    make_ram(&c0->dlmu_c, "DLMU0", map[TC39XB_DLMU0_C].base, map[TC39XB_DLMU0_C].size);
    make_ram(&c1->dlmu_c, "DLMU1", map[TC39XB_DLMU1_C].base, map[TC39XB_DLMU1_C].size);
    make_ram(&c2->dlmu_c, "DLMU2", map[TC39XB_DLMU2_C].base, map[TC39XB_DLMU2_C].size);
    make_ram(&c3->dlmu_c, "DLMU3", map[TC39XB_DLMU3_C].base, map[TC39XB_DLMU3_C].size);
    make_ram(&c4->dlmu_c, "DLMU4", map[TC39XB_DLMU4_C].base, map[TC39XB_DLMU4_C].size);
    make_ram(&c5->dlmu_c, "DLMU5", map[TC39XB_DLMU5_C].base, map[TC39XB_DLMU5_C].size);

    make_ram(&f->dflash0,   "DF0", map[TC39XB_DFLASH0].base, map[TC39XB_DFLASH0].size);
    make_ram(&f->dflash1,   "DF1", map[TC39XB_DFLASH1].base, map[TC39XB_DFLASH1].size);
    make_ram(&f->olda_c,   "OLDA", map[TC39XB_OLDA_C].base, map[TC39XB_OLDA_C].size);
    make_rom(&f->brom_c,   "BROM", map[TC39XB_BROM_C].base, map[TC39XB_BROM_C].size);
    make_ram(&f->lmu0_c,   "LMU0", map[TC39XB_LMU0_C].base, map[TC39XB_LMU0_C].size);
    make_ram(&f->lmu1_c,   "LMU1", map[TC39XB_LMU1_C].base, map[TC39XB_LMU1_C].size);
    make_ram(&f->lmu2_c,   "LMU2", map[TC39XB_LMU2_C].base, map[TC39XB_LMU2_C].size);
    make_ram(&f->emem,     "EMEM", map[TC39XB_EMEM].base, map[TC39XB_EMEM].size);

    make_alias(&c0->pflash_u, "PF0.U", &c0->pflash_c, map[TC39XB_PFLASH0_U].base);
    make_alias(&c1->pflash_u, "PF1.U", &c1->pflash_c, map[TC39XB_PFLASH1_U].base);
    make_alias(&c2->pflash_u, "PF2.U", &c2->pflash_c, map[TC39XB_PFLASH2_U].base);
    make_alias(&c3->pflash_u, "PF3.U", &c3->pflash_c, map[TC39XB_PFLASH3_U].base);
    make_alias(&c4->pflash_u, "PF4.U", &c4->pflash_c, map[TC39XB_PFLASH4_U].base);
    make_alias(&c5->pflash_u, "PF5.U", &c5->pflash_c, map[TC39XB_PFLASH5_U].base);
    make_alias(&c0->dlmu_u, "DLMU0.U", &c0->dlmu_c, map[TC39XB_DLMU0_U].base);
    make_alias(&c1->dlmu_u, "DLMU1.U", &c1->dlmu_c, map[TC39XB_DLMU1_U].base);
    make_alias(&c2->dlmu_u, "DLMU2.U", &c2->dlmu_c, map[TC39XB_DLMU2_U].base);
    make_alias(&c3->dlmu_u, "DLMU3.U", &c3->dlmu_c, map[TC39XB_DLMU3_U].base);
    make_alias(&c4->dlmu_u, "DLMU4.U", &c4->dlmu_c, map[TC39XB_DLMU4_U].base);
    make_alias(&c5->dlmu_u, "DLMU5.U", &c5->dlmu_c, map[TC39XB_DLMU5_U].base);

    make_alias(&f->olda_u,  "OLDA.U", &f->olda_c, map[TC39XB_OLDA_U].base);
    make_alias(&f->brom_u,  "BROM.U", &f->brom_c, map[TC39XB_BROM_U].base);
    make_alias(&f->lmu0_u,  "LMU0.U", &f->lmu0_c, map[TC39XB_LMU0_U].base);
    make_alias(&f->lmu1_u,  "LMU1.U", &f->lmu1_c, map[TC39XB_LMU1_U].base);
    make_alias(&f->lmu2_u,  "LMU2.U", &f->lmu2_c, map[TC39XB_LMU2_U].base);
}


static uint64_t tc39xb_core_read(void *opaque, hwaddr offset, unsigned size)
{
    TriCoreCPU *cpu = opaque;
    if (offset < 0x10000) {
        /* The module starts at F8800000; CSFRs occupy its upper half.
         * Cold CPU kernel-reset status is zero. Kernel reset requests and
         * the remaining lower-half registers are not modeled yet.
         */
        if (offset != 0xd000 && offset != 0xd004 && offset != 0xd008) {
            qemu_log_mask(LOG_UNIMP, "TC397 CPU module read 0x%" HWADDR_PRIx "\n", offset);
        }
        return 0;
    }
    offset -= 0x10000;
    switch (offset) {
    case 0xfd00:
        return (cpu->env.DBGSR & ~6u) | (CPU(cpu)->halted ? 2 : 0);
    case 0xfe04: return psw_read(&cpu->env);
    case 0xfe00: return cpu->env.PCXI;
    case 0xfe08: return cpu->env.PC;
    case 0xfe14: return cpu->env.SYSCON;
    case 0xfe1c: return cpu->env.CORE_ID;
    case 0xfe20: return cpu->env.BIV;
    case 0xfe24: return cpu->env.BTV;
    case 0xfe28: return cpu->env.ISP;
    case 0xfe2c: return cpu->env.ICR;
    case 0xfe38: return cpu->env.FCX;
    case 0xfe3c: return cpu->env.LCX;
    default:
        qemu_log_mask(LOG_UNIMP, "TC397 core register read 0x%" HWADDR_PRIx "\n", offset);
        return 0;
    }
}

static void tc39xb_core_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    TriCoreCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);
    if (offset < 0x10000) {
        qemu_log_mask(LOG_UNIMP, "TC397 CPU module write 0x%" HWADDR_PRIx "\n", offset);
        return;
    }
    offset -= 0x10000;
    switch (offset) {
    case 0xfe08:
        if (cs->halted) {
            cpu->env.PC = value & ~1u;
        }
        break;
    case 0xfe14:
        cpu->env.SYSCON = value;
        if (!(value & (1u << 24))) {
            cs->halted = false;
            cpu_resume(cs);
        } else {
            cs->halted = true;
            cpu_exit(cs);
        }
        break;
    case 0xfd00:
        cpu->env.DBGSR = value & ~6u;
        if ((value & 6) == 2) {
            cs->halted = true;
            cpu_exit(cs);
        } else if ((value & 6) == 4) {
            cpu->env.SYSCON &= ~(1u << 24);
            cs->halted = false;
            cpu_resume(cs);
        }
        break;
    case 0xfe04: psw_write(&cpu->env, value); break;
    case 0xfe00: cpu->env.PCXI = value; break;
    case 0xfe20: cpu->env.BIV = value; break;
    case 0xfe24: cpu->env.BTV = value; break;
    case 0xfe28: cpu->env.ISP = value; break;
    case 0xfe2c: cpu->env.ICR = value; break;
    case 0xfe38: cpu->env.FCX = value; break;
    case 0xfe3c: cpu->env.LCX = value; break;
    default:
        qemu_log_mask(LOG_UNIMP, "TC397 core register write 0x%" HWADDR_PRIx "\n", offset);
    }
}

static const MemoryRegionOps tc39xb_core_ops = {
    .read = tc39xb_core_read,
    .write = tc39xb_core_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },

};

/* CPU5 has architectural CORE_ID=6; TOS=1 is the DMA provider. */
static const unsigned core_ids[TC397_NUM_CPUS] = { 0, 1, 2, 3, 4, 6 };
static const unsigned core_tos[TC397_NUM_CPUS] = { 0, 2, 3, 4, 5, 6 };
static const unsigned port_ids[] = {
    0, 1, 2, 10, 11, 12, 13, 14, 15, 20, 21, 22, 23, 24, 25, 26,
    30, 31, 32, 33, 34, 40, 41,
};

DeviceState *tc39xb_soc_get_port(TC39XBSoCState *s, unsigned port)
{
    assert(port < ARRAY_SIZE(s->port) && s->port[port]);
    return s->port[port];
}

DeviceState *tc39xb_soc_get_qspi(TC39XBSoCState *s, unsigned index)
{
    assert(index < TC397_NUM_QSPI);
    return DEVICE(s->qspi[index]);
}

SSIBus *tc39xb_soc_get_qspi_bus(TC39XBSoCState *s, unsigned index)
{
    assert(index < TC397_NUM_QSPI);
    return s->qspi[index]->bus;
}

DeviceState *tc39xb_soc_get_i2c(TC39XBSoCState *s, unsigned index)
{
    assert(index < TC397_NUM_I2C);
    return s->i2c[index];
}

DeviceState *tc39xb_soc_get_geth(TC39XBSoCState *s)
{
    return s->geth;
}

DeviceState *tc39xb_soc_get_asclin(TC39XBSoCState *s)
{
    return DEVICE(s->asclin);
}

static void tc39xb_halt_cpu(TriCoreCPU *cpu)
{
    cpu->env.SYSCON |= 1u << 24;
    CPU(cpu)->halted = true;
    cpu_exit(CPU(cpu));
}

void tc39xb_soc_set_power(TC39XBSoCState *s, bool powered)
{
    s->power_on = powered;
    if (!powered) {
        for (unsigned i = 0; i < TC397_NUM_CPUS; i++) {
            tc39xb_halt_cpu(&s->cpus[i]);
        }
    }
}

void tc39xb_soc_hold_reset(TC39XBSoCState *s, bool held)
{
    s->reset_held = held;
    if (held) {
        for (unsigned i = 0; i < TC397_NUM_CPUS; i++) {
            tc39xb_halt_cpu(&s->cpus[i]);
        }
    }
}

void tc39xb_soc_set_boot_address(TC39XBSoCState *s, uint32_t entry)
{
    s->has_kernel = true;
    s->entry = entry;
}

static void tc39xb_soc_reset(void *opaque)
{
    TC39XBSoCState *s = opaque;

    for (unsigned i = 0; i < TC397_NUM_CPUS; i++) {
        cpu_reset(CPU(&s->cpus[i]));
    }
    if (!s->power_on || s->reset_held) {
        tc39xb_halt_cpu(&s->cpus[0]);
    }
    if (s->has_kernel) {
        s->cpus[0].env.PC = s->entry;
    }
}

static void tc39xb_connect_irq(TC39XBSoCState *s, DeviceState *dev,
                               unsigned count, unsigned first_source)
{
    for (unsigned irq = 0; irq < count; irq++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), irq,
            qdev_get_gpio_in_named(DEVICE(s->irbus), "irq", first_source + irq));
    }
}

static void tc39xb_realize_cpus(TC39XBSoCState *s, Error **errp)
{
    for (unsigned i = 0; i < TC397_NUM_CPUS; i++) {
        TriCoreCPU *cpu = &s->cpus[i];
        unsigned tos = core_tos[i];
        g_autofree char *name = g_strdup_printf("cpu%u-registers", i);

        if (i) {
            unsigned n = i - 1;
            MemoryRegion *view = &s->cpu_memory[n];

            memory_region_init(view, OBJECT(s), "cpu-memory", UINT64_MAX);
            memory_region_init_alias(&s->shared_memory[n], OBJECT(s),
                "shared-system-memory", get_system_memory(), 0, UINT64_MAX);
            memory_region_add_subregion_overlap(view, 0,
                                                &s->shared_memory[n], -1);
            memory_region_init_alias(&s->local_dspr[n], OBJECT(s),
                "local-dspr", &s->cpu_mem[i].dspr, 0,
                memory_region_size(&s->cpu_mem[i].dspr));
            memory_region_init_alias(&s->local_pspr[n], OBJECT(s),
                "local-pspr", &s->cpu_mem[i].pspr, 0,
                memory_region_size(&s->cpu_mem[i].pspr));
            memory_region_add_subregion(view, 0xd0000000, &s->local_dspr[n]);
            memory_region_add_subregion(view, 0xc0000000, &s->local_pspr[n]);
            object_property_set_link(OBJECT(cpu), "memory", OBJECT(view),
                                     &error_abort);
            qdev_prop_set_bit(DEVICE(cpu), "start-powered-off", true);
        }
        qdev_prop_set_uint32(DEVICE(cpu), "core-id", core_ids[i]);
        if (!qdev_realize(DEVICE(cpu), NULL, errp)) {
            return;
        }
        qdev_connect_gpio_out_named(DEVICE(s->irbus), "isp", tos,
            qdev_get_gpio_in_named(DEVICE(cpu), "tricore.irq", 0));
        qdev_connect_gpio_out_named(DEVICE(cpu), "irq-ack", 0,
            qdev_get_gpio_in_named(DEVICE(s->irbus), "ack", tos));
        memory_region_init_io(&s->core_regs[i], OBJECT(s), &tc39xb_core_ops,
                              cpu, name, 0x20000);
        memory_region_add_subregion(get_system_memory(),
            0xf8800000 + core_ids[i] * 0x20000, &s->core_regs[i]);
    }
}

static void tc39x_soc_realize(DeviceState *dev, Error **errp)
{
    TC39XBSoCState *s = TC39XB_SOC(dev);
    TC39XBSoCClass *sc = TC39XB_SOC_GET_CLASS(s);
    MemoryRegion *sysmem = get_system_memory();
    Error *local_err = NULL;

    qdev_prop_set_uint8(DEVICE(s->irbus), "num-isps", 7);
    qdev_prop_set_uint16(DEVICE(s->irbus), "num-irqs", 1024);
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->irbus), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(s->irbus), 0, 0xf0037000);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->irbus), 1, 0xf0038000);

    tc39x_soc_init_memory_mapping(dev);
    tc39xb_realize_cpus(s, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }
    object_property_add_const_link(OBJECT(s->scu), "cpu", OBJECT(&s->cpus[0]));
    qdev_prop_set_bit(DEVICE(s->sfr), "storage-mode", false);
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->scu), errp) ||
        !sysbus_realize_and_unref(SYS_BUS_DEVICE(s->sfr), errp) ||
        !sysbus_realize_and_unref(SYS_BUS_DEVICE(s->asclin), errp)) {
        return;
    }
    memory_region_add_subregion_overlap(sysmem, sc->memmap[TC39XB_SFR].base,
                                        &s->sfr->iomem, -1);
    memory_region_add_subregion(sysmem, sc->memmap[TC39XB_SCU].base,
                                &s->scu->iomem);
    memory_region_add_subregion(sysmem, sc->memmap[TC39XB_ASCLIN].base,
                                &s->asclin->iomem);
    /* ASCLIN RX, TX and error service providers. */
    sysbus_connect_irq(SYS_BUS_DEVICE(s->asclin), 0,
        qdev_get_gpio_in_named(DEVICE(s->irbus), "irq", 0x15));
    sysbus_connect_irq(SYS_BUS_DEVICE(s->asclin), 1,
        qdev_get_gpio_in_named(DEVICE(s->irbus), "irq", 0x14));
    sysbus_connect_irq(SYS_BUS_DEVICE(s->asclin), 2,
        qdev_get_gpio_in_named(DEVICE(s->irbus), "irq", 0x16));

    for (unsigned i = 0; i < TC397_NUM_CPUS; i++) {
        qdev_connect_clock_in(DEVICE(s->stm[i]), "fstm", s->fstm);
        if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->stm[i]), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(s->stm[i]), 0, 0xf0001000 + i * 0x100);
        tc39xb_connect_irq(s, DEVICE(s->stm[i]), 1, 0xc0 + i * 2);
    }
    for (unsigned i = 0; i < TC397_NUM_QSPI; i++) {
        DeviceState *qspi = DEVICE(s->qspi[i]);

        qdev_connect_clock_in(qspi, "fper", s->fper);
        if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(qspi), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(qspi), 0, 0xf0001c00 + i * 0x100);
        tc39xb_connect_irq(s, qspi, 5, (0xf0 + i * 0x14) / 4);
    }
    for (unsigned i = 0; i < TC397_NUM_I2C; i++) {
        if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->i2c[i]), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(s->i2c[i]), 0, 0xf00c0000 + i * 0x20000);
        sysbus_mmio_map(SYS_BUS_DEVICE(s->i2c[i]), 1, 0xf00d0000 + i * 0x20000);
        tc39xb_connect_irq(s, s->i2c[i], 3, (0x220 + i * 0x10) / 4);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(port_ids); i++) {
        unsigned n = port_ids[i];

        if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->port[n]), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(s->port[n]), 0, 0xf003a000 + n * 0x100);
    }
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->geth), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(s->geth), 0, 0xf001d000);
    tc39xb_connect_irq(s, s->geth, 10, 0x580 / 4);
    qemu_register_reset(tc39xb_soc_reset, s);
}

static DeviceState *tc39xb_child(Object *parent, const char *name,
                                const char *type)
{
    DeviceState *dev = qdev_new(type);

    object_property_add_child(parent, name, OBJECT(dev));
    return dev;
}

static void tc39x_soc_init(Object *obj)
{
    TC39XBSoCState *s = TC39XB_SOC(obj);
    TC39XBSoCClass *sc = TC39XB_SOC_GET_CLASS(s);

    s->power_on = true;
    s->fstm = clock_new(obj, "stm-clock");
    s->fper = clock_new(obj, "qspi-clock");
    /* Fixed functional clocks; full SCU clock-tree modeling remains pending. */
    clock_set_hz(s->fstm, 50000000);
    clock_set_hz(s->fper, 100000000);
    for (unsigned i = 0; i < TC397_NUM_CPUS; i++) {
        g_autofree char *cpu = g_strdup_printf("cpu%u", i);
        g_autofree char *stm = g_strdup_printf("stm%u", i);

        object_initialize_child(obj, cpu, &s->cpus[i], sc->cpu_type);
        s->stm[i] = TRICORE_STM(tc39xb_child(obj, stm, TYPE_TRICORE_STM));
    }
    for (unsigned i = 0; i < TC397_NUM_QSPI; i++) {
        g_autofree char *name = g_strdup_printf("qspi%u", i);

        s->qspi[i] = TRICORE_QSPI(tc39xb_child(obj, name, TYPE_TRICORE_QSPI));
    }
    for (unsigned i = 0; i < TC397_NUM_I2C; i++) {
        g_autofree char *name = g_strdup_printf("i2c%u", i);

        s->i2c[i] = tc39xb_child(obj, name, "tricore-i2c");
    }
    for (unsigned i = 0; i < ARRAY_SIZE(port_ids); i++) {
        unsigned n = port_ids[i];
        g_autofree char *name = g_strdup_printf("port%u", n);

        s->port[n] = tc39xb_child(obj, name, TYPE_TRICORE_PORT);
    }
    s->irbus = TRICORE_IR(tc39xb_child(obj, "irbus", TYPE_TRICORE_IR));
    s->scu = TRICORE_SCU(tc39xb_child(obj, "scu", TYPE_TRICORE_SCU));
    s->sfr = TRICORE_SFR(tc39xb_child(obj, "sfr", TYPE_TRICORE_SFR));
    s->asclin = TRICORE_ASCLIN(tc39xb_child(obj, "asclin", TYPE_TRICORE_ASCLIN));
    s->geth = tc39xb_child(obj, "geth", "tc397-geth");
}

static void tc39x_soc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = tc39x_soc_realize;
    dc->hotpluggable = false;
}

static void tc397b_soc_class_init(ObjectClass *oc, const void *data)
{
    TC39XBSoCClass *sc = TC39XB_SOC_CLASS(oc);

    sc->name = "tc39xb-soc";
    sc->cpu_type = TRICORE_CPU_TYPE_NAME("tc37x");
    sc->memmap = tc39xb_soc_memmap;
}

static const TypeInfo tc39x_soc_types[] = {
    {
        .name = "tc397b-soc",
        .parent = TYPE_TC39XB_SOC,
        .class_init = tc397b_soc_class_init,
    }, {
        .name = TYPE_TC39XB_SOC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(TC39XBSoCState),
        .instance_init = tc39x_soc_init,
        .class_size = sizeof(TC39XBSoCClass),
        .class_init = tc39x_soc_class_init,
        .abstract = true,
    },
};

DEFINE_TYPES(tc39x_soc_types)
