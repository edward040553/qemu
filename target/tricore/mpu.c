/*
 * TC1.8 range based memory protection (non-virtualized execution).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "accel/tcg/internal-common.h"
#include "accel/tcg/getpc.h"
#include "exec/cputlb.h"
#include "exec/helper-proto.h"
#include "exec/target_page.h"
#include "system/tcg.h"
#include "qemu/main-loop.h"

static bool sri_skip_empty_boot;
static uint64_t sri_boot_empty_skips, sri_flush_jobs;
static void sri_boot_empty_dump(void)
{
    fprintf(stderr, "SRIBOOT empty_skips=%" PRIu64 " flush_jobs=%" PRIu64 "\n",
            sri_boot_empty_skips, sri_flush_jobs);
}
static void __attribute__((constructor)) sri_boot_empty_init(void)
{
    sri_skip_empty_boot = getenv("TC4X_SRI_SKIP_EMPTY_BOOT") != NULL;
    if (sri_skip_empty_boot) { atexit(sri_boot_empty_dump); }
}

/* Only a boot-held, halted core can be skipped. The BQL prevents release
 * during this check; its empty TLB cannot contain stale permissions. A core
 * released afterwards will fill from the already updated APU state. Never
 * use this optimization for an ordinary idle or running CPU. */
static bool sri_boot_tlb_empty(CPUState *cs)
{
    bool empty;
    if (!sri_skip_empty_boot || !bql_locked() || cs == current_cpu ||
        !TRICORE_CPU(cs)->boot_halted || !qatomic_read(&cs->halted)) {
        return false;
    }
    qemu_spin_lock(&cs->neg.tlb.c.lock);
    empty = cs->neg.tlb.c.dirty == 0;
    qemu_spin_unlock(&cs->neg.tlb.c.lock);
    return empty;
}

static void sri_tlb_flush_cpu(CPUState *cs, run_on_cpu_data unused)
{
    tlb_flush(cs);
}

/* Device APU configuration is shared by all initiators. Complete the flush
 * before returning from a configuration write, including debugger writes.
 * run_on_cpu() is synchronous in both RR and MTTCG (the caller waits for the
 * queued work to finish), so every target vCPU's TLB is invalidated before
 * this function returns. Calls from the I/O thread while the VM is stopped
 * retain the ordinary run_on_cpu path. No cached state is migrated. */
void tricore_sri_tlb_flush(void)
{
    CPUState *cs;

    if (!tcg_enabled()) {
        return;
    }
    CPU_FOREACH(cs) {
        if (cs->created) {
            if (sri_boot_tlb_empty(cs)) {
                qatomic_inc(&sri_boot_empty_skips);
                continue;
            }
            if (sri_skip_empty_boot) { qatomic_inc(&sri_flush_jobs); }
            run_on_cpu(cs, sri_tlb_flush_cpu, RUN_ON_CPU_NULL);
        }
    }
}

bool tricore_fault_is_csfr(uint32_t reg)
{
    return reg == 0x9010 || reg == 0x9018 || reg == 0x901c || reg == 0x9200;
}

uint32_t tricore_fault_read(CPUTriCoreState *env, uint32_t reg)
{
    switch (reg) {
    case 0x9010: return env->DSTR;
    case 0x9018: return env->DATR;
    case 0x901c: return env->DEADD;
    case 0x9200: return env->PSTR;
    default: return 0;
    }
}

void tricore_fault_write(CPUTriCoreState *env, uint32_t reg)
{
    /* Any write clears status; DEADD is read-only and retains its address. */
    switch (reg) {
    case 0x9010: env->DSTR = 0; break;
    case 0x9018: env->DATR = 0; break;
    case 0x9200: env->PSTR = 0; break;
    }
}

void HELPER(fault_write)(CPUTriCoreState *env, uint32_t reg)
{
    tricore_fault_write(env, reg);
}

void tricore_record_data_fault(CPUTriCoreState *env, uint32_t address,
                               uint32_t cause)
{
    if (tricore_has_feature(env, TRICORE_FEATURE_18) && !env->DSTR) {
        env->DEADD = address;
        env->DSTR = cause;
    }
}

void HELPER(record_data_fault)(CPUTriCoreState *env, uint32_t address,
                              uint32_t cause)
{
    tricore_record_data_fault(env, address, cause);
}

void tricore_record_program_fault(CPUTriCoreState *env, uint32_t cause)
{
    if (tricore_has_feature(env, TRICORE_FEATURE_18) && !env->PSTR) {
        env->PSTR = cause;
    }
}

bool tricore_mpu_is_csfr(uint32_t reg)
{
    return !(reg & 3) &&
           ((reg >= 0xc000 && reg < 0xc100) ||
            (reg >= 0xd000 && reg < 0xd100) ||
            (reg >= 0xe000 && reg < 0xe030) ||
            (reg >= 0xe040 && reg < 0xe070));
}

static uint32_t *mpu_register(CPUTriCoreState *env, uint32_t reg,
                              uint32_t *mask)
{
    unsigned bank = (reg >> 6) & 1;
    unsigned set = (reg & 0xf) / 4 + bank * 4;

    if (reg & 3) {
        return NULL;
    }
    if (reg >= 0xc000 && reg < 0xc0c0) {
        *mask = ~7u;
        return &env->mpu_dpr[(reg - 0xc000) / 4];
    }
    if (reg >= 0xd000 && reg < 0xd080) {
        *mask = ~31u;
        return &env->mpu_cpr[(reg - 0xd000) / 4];
    }
    switch (reg & ~0x4fu) {
    case 0xe000:
        *mask = 0xffff;
        return &env->mpu_cpxe[set];
    case 0xe010:
        *mask = 0xffffff;
        return &env->mpu_dpre[set];
    case 0xe020:
        *mask = 0xffffff;
        return &env->mpu_dpwe[set];
    default:
        return NULL;
    }
}

uint32_t tricore_mpu_read(CPUTriCoreState *env, uint32_t reg)
{
    uint32_t mask;
    uint32_t *p = mpu_register(env, reg, &mask);

    return p ? *p & mask : 0;
}

void tricore_mpu_write(CPUTriCoreState *env, uint32_t reg, uint32_t value)
{
    uint32_t mask;
    uint32_t *p = mpu_register(env, reg, &mask);

    if (p) {
        *p = value & mask;
    }
}

uint32_t HELPER(mpu_read)(CPUTriCoreState *env, uint32_t reg)
{
    return tricore_mpu_read(env, reg);
}

void HELPER(mpu_write)(CPUTriCoreState *env, uint32_t reg, uint32_t value)
{
    tricore_mpu_write(env, reg, value);
}

static bool mpu_permits(const uint32_t *ranges, uint32_t enabled,
                        uint32_t address)
{
    while (enabled) {
        unsigned range = ctz32(enabled);

        if (address >= ranges[2 * range] && address < ranges[2 * range + 1]) {
            return true;
        }
        enabled &= enabled - 1;
    }
    return false;
}

static bool datacheck_stats_enabled;
static uint64_t datacheck_stats_count;
static uint64_t datacheck_stats_cpu_ns;
static uint64_t datacheck_stats_wall_ns;

static int64_t datacheck_stats_clock(clockid_t clock_id)
{
    struct timespec now;

    clock_gettime(clock_id, &now);
    return (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
}

static void datacheck_stats_dump(void)
{
    if (datacheck_stats_enabled && datacheck_stats_count) {
        fprintf(stderr,
                "DATACHECK count=%" PRIu64 " cpu_ns=%" PRIu64
                " wall_ns=%" PRIu64 " cpu_per=%" PRIu64 "\n",
                datacheck_stats_count, datacheck_stats_cpu_ns,
                datacheck_stats_wall_ns,
                datacheck_stats_cpu_ns / datacheck_stats_count);
    }
}

static void __attribute__((constructor)) datacheck_stats_init(void)
{
    datacheck_stats_enabled = getenv("TC4X_DATACHECK_STATS") != NULL;
    if (datacheck_stats_enabled) {
        atexit(datacheck_stats_dump);
    }
}

unsigned tricore_mpu_violation(CPUTriCoreState *env, uint32_t address,
                               unsigned size, unsigned access)
{
    unsigned set = extract32(env->PSW, 12, 2) |
                   (extract32(env->PSW, 15, 1) << 2);
    unsigned tin = 0;

    if (!tricore_has_feature(env, TRICORE_FEATURE_18) ||
        !(env->SYSCON & MASK_SYSCON_PRO_TEN)) {
        return 0;
    }

    if (access & TRICORE_MPU_EXEC) {
        /* The complete instruction must be covered, possibly by two ranges. */
        for (unsigned i = 0; i < size; i++) {
            if (!mpu_permits(env->mpu_cpr, env->mpu_cpxe[set], address + i)) {
                tin = TIN1_MPX;
                break;
            }
        }
    } else {
        /* TC1.8 checks only the base address of a data access. */
        if ((access & TRICORE_MPU_READ) &&
            !mpu_permits(env->mpu_dpr, env->mpu_dpre[set], address)) {
            tin = TIN1_MPR;
        } else if ((access & TRICORE_MPU_WRITE) &&
                   !mpu_permits(env->mpu_dpr, env->mpu_dpwe[set], address)) {
            tin = TIN1_MPW;
        }
    }
    return tin;
}

bool tricore_sri_memory(CPUTriCoreState *env, uint32_t address)
{
    TriCoreCPU *cpu = env_archcpu(env);
    uint32_t normalized = address & ~cpu->sri_alias_mask;
    unsigned segment = address >> 28;

    if (segment >= 2 && segment <= 7) {
        unsigned bank = 7 - segment;

        /* Native-board topology enables only remote DSPR data checks.
         * Own local/global DSPR data retains the direct DMI path. */
        if (bank != (env->CORE_ID & 7) &&
            (address & 0x0fffffffu) < cpu->sri_dspr_size[bank]) {
            return true;
        }
    }
    return normalized >= cpu->sri_memory_base &&
           normalized - cpu->sri_memory_base < cpu->sri_memory_size;
}

bool tricore_sri_access_allowed(CPUTriCoreState *env, uint32_t address,
                                unsigned size, unsigned access, bool report)
{
    TriCoreCPU *cpu = env_archcpu(env);
    MemTxAttrs attrs = tricore_cpu_transaction_attrs(env);

    if (access & TRICORE_MPU_EXEC) {
        /* TC4 program masters have distinct TAGs from CPU data masters. */
        attrs.requester_id = 40 + (env->CORE_ID & 7);
    }
    return !cpu->sri_access || cpu->sri_access(cpu->sri_opaque, address, size,
                                             access, attrs, report);
}

void tricore_sri_check(CPUTriCoreState *env, uint32_t address, unsigned size,
                       unsigned access, uintptr_t retaddr)
{
    CPUState *cpu = env_cpu(env);

    if (tricore_sri_access_allowed(env, address, size, access, false)) {
        return;
    }
    /* SMU alarms touch virtual-clock state. A TLB/helper fault can occur
     * before an ordinary MMIO boundary, so rewind before any alarm or fault
     * status is recorded. The pure query has already released the BQL. */
    if (!cpu->neg.can_do_io) {
        cpu_io_recompile(cpu, retaddr);
    }
    if (!tricore_sri_access_allowed(env, address, size, access, true)) {
        if (access & TRICORE_MPU_EXEC) {
            tricore_record_program_fault(env, TRICORE_PSTR_FBE);
            tricore_raise_exception(env, TRAPC_SYSBUS, TIN4_PSE, retaddr);
        } else {
            tricore_record_data_fault(env, address, TRICORE_DSTR_LBE);
            tricore_raise_exception(env, TRAPC_SYSBUS, TIN4_DSE, retaddr);
        }
    }
}

void tricore_mpu_check(CPUTriCoreState *env, uint32_t address, unsigned size,
                       unsigned access, uintptr_t retaddr)
{
    unsigned tin = tricore_mpu_violation(env, address, size, access);

    if (tin) {
        if (tin == TIN1_MPR || tin == TIN1_MPW) {
            tricore_record_data_fault(env, address, TRICORE_DSTR_MPE);
        }
        tricore_raise_exception(env, TRAPC_PROT, tin, retaddr);
    }
    /* Translation can read ahead; only executed instructions raise alarms. */
    if ((access & TRICORE_MPU_EXEC) && tricore_sri_memory(env, address)) {
        tricore_sri_check(env, address, size, access, retaddr);
    }
}

void HELPER(mpu_check)(CPUTriCoreState *env, uint32_t address, uint32_t size,
                      uint32_t access)
{
    tricore_mpu_check(env, address, size, access, GETPC());
}

void tricore_data_check(CPUTriCoreState *env, uint32_t address, unsigned size,
                        unsigned align, unsigned access, uintptr_t retaddr)
{
    int64_t stats_cpu_start = 0;
    int64_t stats_wall_start = 0;
    bool peripheral = address >= 0xe0000000u;
    uint32_t csfr_base = 0xf8800000u + (env->CORE_ID & 7) * 0x40000u;
    uint32_t cause = 0;

    if (datacheck_stats_enabled) {
        stats_cpu_start = datacheck_stats_clock(CLOCK_THREAD_CPUTIME_ID);
        stats_wall_start = datacheck_stats_clock(CLOCK_MONOTONIC);
    }

    if (!tricore_has_feature(env, TRICORE_FEATURE_18)) {
        return;
    }
    /* TC4 cores must use MFCR/MTCR to access their own CSFR banks. */
    if (address >= csfr_base + 0x10000 && address < csfr_base + 0x40000) {
        cause = TRICORE_DSTR_CAC;
    } else if ((address & 0x0fffffffu) + size > 0x10000000u) {
        cause = TRICORE_DSTR_SCE;
    } else if (size == 64 && peripheral) {
        cause = TRICORE_DSTR_CLE;
    }
    if (cause) {
        tricore_record_data_fault(env, address, cause);
        tricore_raise_exception(env, TRAPC_INSN_ERR, TIN2_MEM, retaddr);
    }
    /* ALN precedes MPN, MPP, MPR and MPW (TC1.8 volume 1, table 10). */
    if (address & ((peripheral ? size : align) - 1)) {
        tricore_record_data_fault(env, address, TRICORE_DSTR_ALN);
        tricore_raise_exception(env, TRAPC_INSN_ERR, TIN2_ALN, retaddr);
    }
    if (!address) {
        tricore_raise_exception(env, TRAPC_PROT, TIN1_MPN, retaddr);
    }
    if (peripheral && extract32(env->PSW, 10, 2) == TRICORE_PRIV_UM0) {
        tricore_raise_exception(env, TRAPC_PROT, TIN1_MPP, retaddr);
    }
    tricore_mpu_check(env, address, size, access, retaddr);
    /* A cached first page must not defer a crossing read's SRI fault to
     * the second TLB fill: that would change DEADD from the transfer's
     * original address to the next page. Check the same transfers used
     * by the load before either half is read. LD.DD uses two 8-byte loads;
     * aligned context transfers cannot straddle a target page. */
    if (access == TRICORE_MPU_READ &&
        (address & ~TARGET_PAGE_MASK) + size > TARGET_PAGE_SIZE &&
        tricore_sri_memory(env, address)) {
        for (unsigned offset = 0; offset < size; offset += 8) {
            tricore_sri_check(env, address + offset, MIN(size - offset, 8),
                              TRICORE_MPU_READ, retaddr);
        }
    }
    /* A locked read-modify-write sequence to a modeled PROT is forbidden even
     * in Init with no owner. Reject its read phase before any side effect.
     * These are the bus addresses, not the local CSFR short addresses. */
    if (access == (TRICORE_MPU_READ | TRICORE_MPU_WRITE)) {
        bool prot = false, cpu_prot = false;

        if (address >= 0xf8800000u && address < 0xf8980000u) {
            uint32_t offset = address & 0x3ffff;

            prot = offset == 0xe008 || offset == 0xe048 ||
                   offset == 0xe080 || offset == 0xe088 ||
                   offset == 0xe0c0 || offset == 0xe0d8;
            cpu_prot = prot;
        } else if (address >= 0xf003a000u && address < 0xf0044400u) {
            unsigned port = (address - 0xf003a000u) / 0x400;
            uint32_t offset = address & 0x3ff;
            bool present = port <= 4 || port == 10 ||
                           (port >= 13 && port <= 16) ||
                           (port >= 20 && port <= 23) || port == 25 ||
                           (port >= 30 && port <= 35) || port == 40;

            /* PORT PROTSE and eight ACCGRP.PROTE registers. The holes
             * between actual port banks are not protection registers. */
            prot = present && (offset == 0x30 ||
                   (offset >= 0xac && offset <= 0x18c &&
                    ((offset - 0xac) & 0x1f) == 0));
        } else if (address >= 0xf4401000u && address < 0xf4402000u) {
            uint32_t offset = address & 0x1ff;

            prot = offset == 0x20 || offset == 0x24;
        } else if (address >= 0xf44c0000u && address < 0xf4520000u) {
            uint32_t offset = address & 0x1ffff;

            prot = offset == 0x10020 || offset == 0x10024;
        } else if (address >= 0xf4700000u && address < 0xf47a0000u) {
            uint32_t offset = address & 0x1ffff;

            prot = offset == 0x10018 || offset == 0x1001c;
        } else if (address >= 0xf4410000u && address < 0xf4418000u) {
            uint32_t offset = address & 0x3fff;
            uint32_t rp_limit = address < 0xf4414000u ? 0x1800 : 0x1400;

            prot = offset == 0x24 || offset == 0x28 ||
                   (offset >= 0x1000 && offset < rp_limit &&
                    (offset & 0x7f) == 0x20);
        }
        if (prot) {
            TriCoreCPU *cpu = env_archcpu(env);

            if (cpu_prot && cpu->register_apu_violation) {
                /* Rewind before latching status or touching the SMU clock. */
                if (!CPU(cpu)->neg.can_do_io) {
                    cpu_io_recompile(CPU(cpu), retaddr);
                }
                cpu->register_apu_violation(cpu->register_apu_opaque,
                    address, tricore_cpu_transaction_attrs(env));
            }
            tricore_record_data_fault(env, address, TRICORE_DSTR_LBE);
            tricore_raise_exception(env, TRAPC_SYSBUS, TIN4_DSE, retaddr);
        }
        /* LMU locked RMW checks both grants before the read phase. */
        tricore_sri_check(env, address, size, access, retaddr);
    }

    if (datacheck_stats_enabled) {
        datacheck_stats_cpu_ns +=
            datacheck_stats_clock(CLOCK_THREAD_CPUTIME_ID) -
            stats_cpu_start;
        datacheck_stats_wall_ns +=
            datacheck_stats_clock(CLOCK_MONOTONIC) - stats_wall_start;
        datacheck_stats_count++;
    }
}

void HELPER(data_check)(CPUTriCoreState *env, uint32_t address, uint32_t size,
                       uint32_t align, uint32_t access)
{
    tricore_data_check(env, address, size, align, access, GETPC());
}

void HELPER(circ_check)(CPUTriCoreState *env, uint32_t base, uint32_t reg,
                      uint32_t size, uint32_t align, uint32_t access)
{
    uint32_t index = reg & 0xffff;
    uint32_t length = reg >> 16;
    uint32_t address = base + index;
    unsigned span = index < length ? MIN(size, length - index) : size;

    /* TC1.8 volume 1, 2.5.5 and table 10: MEM precedes ALN. */
    if ((base ^ address) & 0xf0000000u) {
        tricore_record_data_fault(env, address, TRICORE_DSTR_SDE);
        tricore_raise_exception(env, TRAPC_INSN_ERR, TIN2_MEM, GETPC());
    }
    if (address >= 0xe0000000u) {
        tricore_raise_exception(env, TRAPC_INSN_ERR, TIN2_MEM, GETPC());
    }
    /* The tail after a circular wrap starts at base, not address + span. */
    if ((address & 0x0fffffffu) + span > 0x10000000u) {
        tricore_record_data_fault(env, address, TRICORE_DSTR_SCE);
        tricore_raise_exception(env, TRAPC_INSN_ERR, TIN2_MEM, GETPC());
    }
    if ((base & 7) || (length & (size - 1)) || index >= length ||
        (address & (align - 1))) {
        tricore_record_data_fault(env, address, TRICORE_DSTR_ALN);
        tricore_raise_exception(env, TRAPC_INSN_ERR, TIN2_ALN, GETPC());
    }
    if (!address) {
        tricore_raise_exception(env, TRAPC_PROT, TIN1_MPN, GETPC());
    }
    tricore_mpu_check(env, address, size, access, GETPC());
}
