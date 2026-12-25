/*
 *  Copyright (c) 2012-2014 Bastian Koppelmann C-Lab/University Paderborn
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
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
#include "qemu/log.h"
#include "hw/core/registerfields.h"
#include "cpu.h"
#include "accel/tcg/cpu-ops.h"
#include "system/memory.h"
#include "exec/cputlb.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"
#include "fpu/softfloat-helpers.h"
#include "qemu/qemu-print.h"

enum {
    TLBRET_PROT = -5,
    TLBRET_DIRTY = -4,
    TLBRET_INVALID = -3,
    TLBRET_NOMATCH = -2,
    TLBRET_BADADDR = -1,
    TLBRET_MATCH = 0
};

static int get_physical_address(CPUTriCoreState *env, hwaddr *physical,
                                int *prot, vaddr address,
                                MMUAccessType access_type, int mmu_idx)
{
    *physical = address & 0xFFFFFFFF;
    *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;

    if (access_type == MMU_INST_FETCH &&
        tricore_mpu_violation(env, address, 1, TRICORE_MPU_EXEC)) {
        return TLBRET_PROT;
    }

    /* TC1.6/TC1.8 8.3: segments E and F are peripheral space.
     * Instruction fetch from peripheral space is rejected by the
     * bus fabric and raises Class 4 TIN 1 PSE on real silicon.
     */
    if ((address & 0xE0000000u) == 0xE0000000u) {
        /* A preceding data access must not cache execute permission here. */
        *prot &= ~PAGE_EXEC;
        if (access_type == MMU_INST_FETCH) {
            return TLBRET_BADADDR;
        }
    }

    return TLBRET_MATCH;
}

hwaddr tricore_cpu_get_phys_addr_debug(CPUState *cs, vaddr addr)
{
    TriCoreCPU *cpu = TRICORE_CPU(cs);
    hwaddr phys_addr;
    int prot;
    int mmu_idx = cpu_mmu_index(cs, false);

    if (get_physical_address(&cpu->env, &phys_addr, &prot, addr,
                             MMU_DATA_LOAD, mmu_idx)) {
        return -1;
    }
    return phys_addr;
}

static void raise_mmu_exception(CPUTriCoreState *env, vaddr address,
                                MMUAccessType rw, int tlb_error)
{
    CPUState *cs = env_cpu(env);

    if (tlb_error == TLBRET_PROT) {
        cs->exception_index = TRAPC_PROT;
        env->tin = TIN1_MPX;
        return;
    }
    cs->exception_index = TRAPC_SYSBUS;
    env->tin = (rw == MMU_INST_FETCH) ? TIN4_PSE : TIN4_DSE;
    if (rw == MMU_INST_FETCH) {
        tricore_record_program_fault(env, TRICORE_PSTR_FPE);
    }
}

static uint64_t mmu_fills[8][3][16];
static uint64_t mmu_pages[16384];
static uint32_t mmu_page_first[16384], mmu_page_pc[16384];

static uint64_t mmu_attrs[8][8][8], mmu_prs[8];
static bool mmu_count_enabled;
static gsize mmu_count_initialized;
static void mmu_count_dump(void)
{
    for (unsigned p = 0; p < 16384; p++) {
        if (mmu_pages[p]) {
            fprintf(stderr, "MMUPAGE page=%08x count=%" PRIu64 " first=%08x pc=%08x\n",
                    0xf0000000u + (p << 14), mmu_pages[p], mmu_page_first[p], mmu_page_pc[p]);
        }
    }

    for (unsigned c = 0; c < 8; c++) {
        for (unsigned rw = 0; rw < 3; rw++) {
            for (unsigned seg = 0; seg < 16; seg++) {
                if (mmu_fills[c][rw][seg]) {
                    fprintf(stderr, "MMUCOUNT cpu=%u rw=%u seg=%x fills=%" PRIu64 "\n",
                            c, rw, seg, mmu_fills[c][rw][seg]);
                }
            }
        }
        for (unsigned old = 0; old < 8; old++) {
            for (unsigned next = 0; next < 8; next++) {
                if (mmu_attrs[c][old][next]) {
                    fprintf(stderr, "MMUATTR cpu=%u old=%u new=%u count=%" PRIu64 "\n",
                            c, old, next, mmu_attrs[c][old][next]);
                }
            }
        }
        fprintf(stderr, "MMUPRS cpu=%u count=%" PRIu64 "\n", c, mmu_prs[c]);
    }
}
static bool mmu_count_active(void)
{
    if (g_once_init_enter(&mmu_count_initialized)) {
        mmu_count_enabled = getenv("TC4X_MMU_COUNTS") != NULL;
        if (mmu_count_enabled) { atexit(mmu_count_dump); }
        g_once_init_leave(&mmu_count_initialized, 1);
    }
    return mmu_count_enabled;
}
void tricore_diag_psw(CPUTriCoreState *env, uint32_t old, uint32_t next)
{
    unsigned c = env->CORE_ID & 7;
    if (mmu_count_active()) {
        unsigned a = ((old >> 10) & 3) | (!!(old & MASK_PSW_S) << 2);
        unsigned b = ((next >> 10) & 3) | (!!(next & MASK_PSW_S) << 2);
        mmu_attrs[c][a][b]++;
        if ((old ^ next) & (MASK_PSW_PRS | MASK_PSW_PRS2)) { mmu_prs[c]++; }
    }
}

bool tricore_cpu_tlb_fill(CPUState *cs, vaddr address, int size,
                          MMUAccessType rw, int mmu_idx,
                          bool probe, uintptr_t retaddr)
{
    CPUTriCoreState *env = cpu_env(cs);
    hwaddr physical;
    int prot;
    int ret;

    if (mmu_count_active()) {
        mmu_fills[env->CORE_ID & 7][rw][address >> 28]++;
        if (env->CORE_ID == 0 && rw == MMU_DATA_LOAD && (address >> 28) == 15) {
            unsigned page = (address >> 14) & 16383;
            if (!mmu_pages[page]) {
                mmu_page_first[page] = address;
                mmu_page_pc[page] = env->PC;
            }
            mmu_pages[page]++;
        }
    }

    ret = get_physical_address(env, &physical, &prot,
                               address, rw, mmu_idx);

    qemu_log_mask(CPU_LOG_MMU, "%s address=0x%" VADDR_PRIx " ret %d physical "
                  HWADDR_FMT_plx " prot %d\n",
                  __func__, address, ret, physical, prot);

    if (ret == TLBRET_MATCH) {
        bool lmu = tricore_sri_memory(env, address);
        vaddr page = address & TARGET_PAGE_MASK;
        vaddr page_size = TARGET_PAGE_SIZE;
        MemTxAttrs attrs = tricore_cpu_transaction_attrs(env);

        if (lmu && rw == MMU_DATA_LOAD) {
            if (probe) {
                if (!tricore_sri_access_allowed(env, address, MAX(size, 1),
                                                TRICORE_MPU_READ, false)) {
                    return false;
                }
            } else {
                tricore_sri_check(env, address, MAX(size, 1),
                                  TRICORE_MPU_READ, retaddr);
            }
        }
        /* A page may cache data-read permission only if every APU granule
         * grants the current initiator. This applies to fills caused by
         * writes or instruction fetch too, since they also install READ.
         * Mixed-permission pages retain the sub-page entry: cputlb marks it
         * invalid so every access (including CSA reads) is checked again.
         * APU updates flush all CPUs; PSW attribute changes flush this CPU.
         * LMU writes retain ROMD callbacks and instruction execution retains
         * its independent program-master checks. */
        if (lmu && !tricore_sri_access_allowed(env, page, TARGET_PAGE_SIZE,
                                              TRICORE_MPU_READ, false)) {
            page_size = 64;
        }
        if (lmu && !tricore_sri_access_allowed(env, page, TARGET_PAGE_SIZE,
                                              TRICORE_MPU_WRITE, false)) {
            if (rw == MMU_DATA_STORE &&
                TRICORE_CPU(cs)->has_debug_memory) {
                /* Same initiator attributes, but the checked bus view.
                 * A denied LMU write alarms and inhibits data, not DAE. */
                attrs.space = 1;
            } else {
                prot &= ~PAGE_WRITE;
            }
        }
        tlb_set_page_with_attrs(cs, address & TARGET_PAGE_MASK,
                               physical & TARGET_PAGE_MASK, attrs, prot,
                               mmu_idx, page_size);
        return true;
    } else {
        assert(ret < 0);
        if (probe) {
            return false;
        }
        raise_mmu_exception(env, address, rw, ret);
        tricore_raise_exception(env, cs->exception_index, env->tin, retaddr);
    }
}

void fpu_set_state(CPUTriCoreState *env)
{
    switch (extract32(env->PSW, 24, 2)) {
    case 0:
        set_float_rounding_mode(float_round_nearest_even, &env->fp_status);
        break;
    case 1:
        set_float_rounding_mode(float_round_up, &env->fp_status);
        break;
    case 2:
        set_float_rounding_mode(float_round_down, &env->fp_status);
        break;
    case 3:
        set_float_rounding_mode(float_round_to_zero, &env->fp_status);
        break;
    }

    set_flush_inputs_to_zero(1, &env->fp_status);
    set_flush_to_zero(1, &env->fp_status);
    set_float_detect_tininess(float_tininess_before_rounding, &env->fp_status);
    set_float_ftz_detection(float_ftz_before_rounding, &env->fp_status);
    set_default_nan_mode(1, &env->fp_status);
    /* Default NaN pattern: sign bit clear, frac msb set */
    set_float_default_nan_pattern(0b01000000, &env->fp_status);
}

uint32_t psw_read(CPUTriCoreState *env)
{
    /* clear all USB bits */
    env->PSW &= 0x7ffffff;
    /* now set them from the cache */
    env->PSW |= ((env->PSW_USB_C != 0) << 31);
    env->PSW |= ((env->PSW_USB_V   & (1 << 31))  >> 1);
    env->PSW |= ((env->PSW_USB_SV  & (1 << 31))  >> 2);
    env->PSW |= ((env->PSW_USB_AV  & (1 << 31))  >> 3);
    env->PSW |= ((env->PSW_USB_SAV & (1 << 31))  >> 4);

    return env->PSW;
}

bool tricore_tb_context_key;
static uint64_t psw_context_flushes[8];

static void psw_context_dump(void)
{
    for (unsigned i = 0; i < ARRAY_SIZE(psw_context_flushes); i++) {
        fprintf(stderr, "PSWCONTEXT cpu=%u flushes=%" PRIu64 "\n",
                i, qatomic_read(&psw_context_flushes[i]));
    }
}

static void __attribute__((constructor)) psw_context_init(void)
{
    /* The PSW attribute context is a target correctness key for TC1.8:
     * changing S/PRS/IO must not invalidate unrelated translation blocks.
     * Keep the fast path enabled by default; TC4X_TB_CONTEXT_KEY=0 is an
     * explicit diagnostic fallback to the old full-flush behaviour. */
    const char *setting = getenv("TC4X_TB_CONTEXT_KEY");
    tricore_tb_context_key = !setting || strcmp(setting, "0") != 0;
    if (tricore_tb_context_key && getenv("TC4X_PSW_CONTEXT_STATS")) {
        atexit(psw_context_dump);
    }
}

void tricore_psw_tlb_flush(CPUTriCoreState *env)
{
    CPUState *cpu = env_cpu(env);
    if (tricore_tb_context_key &&
        tricore_has_feature(env, TRICORE_FEATURE_18)) {
        /* PSW changes attributes, not address translation. Its complete
         * attribute context is part of cpu_get_tb_cpu_state(). APU/MPU
         * register changes must continue using the ordinary flush APIs. */
        tlb_flush_keep_jmp_cache(cpu);
        if (cpu->cpu_index < ARRAY_SIZE(psw_context_flushes)) {
            qatomic_inc(&psw_context_flushes[cpu->cpu_index]);
        }
    } else {
        tlb_flush(cpu);
    }
}

void psw_write(CPUTriCoreState *env, uint32_t val)
{
    bool fpu_rm_changed = !!((env->PSW ^ val) & MASK_PSW_FPU_RM);

    if (tricore_has_feature(env, TRICORE_FEATURE_18) &&
        ((env->PSW ^ val) & TRICORE_PSW_ATTR_MASK)) {
        tricore_diag_psw(env, env->PSW, val);
        tricore_psw_tlb_flush(env);
    }
    env->PSW_USB_C = (val & MASK_USB_C);
    env->PSW_USB_V = (val & MASK_USB_V) << 1;
    env->PSW_USB_SV = (val & MASK_USB_SV) << 2;
    env->PSW_USB_AV = (val & MASK_USB_AV) << 3;
    env->PSW_USB_SAV = (val & MASK_USB_SAV) << 4;
    env->PSW = val;

    if (fpu_rm_changed) {
        fpu_set_state(env);
    }
}

#define FIELD_GETTER_WITH_FEATURE(NAME, REG, FIELD, FEATURE)     \
uint32_t NAME(CPUTriCoreState *env)                             \
{                                                                \
    if (tricore_has_feature(env, TRICORE_FEATURE_##FEATURE)) {   \
        return FIELD_EX32(env->REG, REG, FIELD ## _ ## FEATURE); \
    }                                                            \
    return FIELD_EX32(env->REG, REG, FIELD ## _13);              \
}

#define FIELD_GETTER(NAME, REG, FIELD)       \
uint32_t NAME(CPUTriCoreState *env)         \
{                                            \
    return FIELD_EX32(env->REG, REG, FIELD); \
}

#define FIELD_SETTER_WITH_FEATURE(NAME, REG, FIELD, FEATURE)              \
void NAME(CPUTriCoreState *env, uint32_t val)                            \
{                                                                         \
    if (tricore_has_feature(env, TRICORE_FEATURE_##FEATURE)) {            \
        env->REG = FIELD_DP32(env->REG, REG, FIELD ## _ ## FEATURE, val); \
    } else {                                                              \
        env->REG = FIELD_DP32(env->REG, REG, FIELD ## _13, val);          \
    }                                                                     \
}

#define FIELD_SETTER(NAME, REG, FIELD)                \
void NAME(CPUTriCoreState *env, uint32_t val)        \
{                                                     \
    env->REG = FIELD_DP32(env->REG, REG, FIELD, val); \
}

FIELD_GETTER_WITH_FEATURE(pcxi_get_pcpn, PCXI, PCPN, 161)
FIELD_SETTER_WITH_FEATURE(pcxi_set_pcpn, PCXI, PCPN, 161)
FIELD_GETTER_WITH_FEATURE(pcxi_get_pie, PCXI, PIE, 161)
FIELD_SETTER_WITH_FEATURE(pcxi_set_pie, PCXI, PIE, 161)
FIELD_GETTER_WITH_FEATURE(pcxi_get_ul, PCXI, UL, 161)
FIELD_SETTER_WITH_FEATURE(pcxi_set_ul, PCXI, UL, 161)
FIELD_GETTER(pcxi_get_pcxs, PCXI, PCXS)
FIELD_GETTER(pcxi_get_pcxo, PCXI, PCXO)

FIELD_GETTER_WITH_FEATURE(icr_get_ie, ICR, IE, 161)
FIELD_SETTER_WITH_FEATURE(icr_set_ie, ICR, IE, 161)
FIELD_GETTER(icr_get_ccpn, ICR, CCPN)
FIELD_SETTER(icr_set_ccpn, ICR, CCPN)

bool tricore_boot_pretranslate_safe(CPUState *cpu, vaddr pc)
{
    CPUTriCoreState *env = cpu_env(cpu);
    /* Only direct program-flash mappings; no peripheral, LMU, IOMMU, or
     * speculative MPU checks that could record architectural side effects. */
    if ((env->SYSCON & MASK_SYSCON_PRO_TEN) || (pc >> 32) ||
        ((pc >> 28) != 8 && (pc >> 28) != 10)) { return false; }
    for (unsigned i = 0; i < 2; i++) {
        hwaddr base = (pc & TARGET_PAGE_MASK) + i * TARGET_PAGE_SIZE;
        hwaddr offset, len = TARGET_PAGE_SIZE;
        MemoryRegion *mr = address_space_translate(cpu_get_address_space(cpu, 0),
            base, &offset, &len, false, MEMTXATTRS_UNSPECIFIED);
        if (!memory_region_is_ram(mr) || memory_region_is_ram_device(mr) ||
            len < TARGET_PAGE_SIZE) { return false; }
    }
    return true;
}

void tricore_boot_pretranslate(CPUState *cpu)
{
    CPUTriCoreState *env = cpu_env(cpu);
    g_autofree CPUTriCoreState *saved = g_memdup2(env, sizeof(*env));
    tcg_cpu_boot_pretranslate(cpu);
    g_assert(memcmp(saved, env, sizeof(*env)) == 0);
}
