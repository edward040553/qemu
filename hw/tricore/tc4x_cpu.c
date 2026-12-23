#include "qemu/osdep.h"
#include "hw/core/clock.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/intc/tc4x_ir.h"
#include "hw/tricore/tc4x_stm.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/typedefs.h"
#include "qemu/units.h"
#include "qom/object.h"
#include "elf.h"
#include "tc4x_cpu.h"
#include "cpu-qom.h"
#include "cpu.h"
#include "system/memory.h"
#include "system/reset.h"
#include <stdbool.h>
#include <stdlib.h>

#define TC4X_PFLASH_C_BASE  0x80000000ULL
#define TC4X_PFLASH_NC_BASE 0xA0000000ULL
#define TC4X_PFLASH_STRIDE  0x00400000ULL

static int64_t secondary_start_delay_ns;
static uint32_t secondary_start_delay_mask = 0xff;

static void __attribute__((constructor)) tc4x_cpu_boot_delay_init(void)
{
    const char *delay = getenv("TC4X_SECONDARY_BOOT_DELAY_MS");
    const char *mask = getenv("TC4X_SECONDARY_BOOT_DELAY_MASK");

    if (delay) {
        secondary_start_delay_ns =
            MAX(0, g_ascii_strtoll(delay, NULL, 0)) * 1000000LL;
    }
    if (mask) {
        secondary_start_delay_mask =
            g_ascii_strtoull(mask, NULL, 0) & 0xff;
    }
}

static void tc4x_cpu_reset(void *opaque);

typedef struct TC4xKernelResetWork {
    TC4xCPUState *cpu;
    uint64_t generation;
} TC4xKernelResetWork;

static void tc4x_cpu_kernel_reset_work(CPUState *cs, run_on_cpu_data data)
{
    TC4xKernelResetWork *work = data.host_ptr;
    TC4xCPUState *s = work->cpu;

    if (work->generation == s->kernel_reset_generation && s->kernel_reset_cause) {
        uint32_t status = (s->krst0 & 6) | s->kernel_reset_cause;
        bool nmi_level = s->tricore->nmi_level;
        bool reset_level = s->kernel_reset_level;
        uint32_t prot[4];
        uint32_t apu[6], shadow[6];
        uint32_t stm_apu[6], stm_shadow[6];

        memcpy(prot, s->tricore->env.cpu_prot, sizeof(prot));
        memcpy(apu, s->tricore->env.sfr_apu, sizeof(apu));
        memcpy(shadow, s->tricore->env.sfr_apu_shadow, sizeof(shadow));
        memcpy(stm_apu, s->tricore->env.stm_apu, sizeof(stm_apu));
        memcpy(stm_shadow, s->tricore->env.stm_apu_shadow, sizeof(stm_shadow));

        /* Reset only the core. STM, IR, RAM and the clock tree keep running. */
        tc4x_cpu_reset(s);
        memcpy(s->tricore->env.cpu_prot, prot, sizeof(prot));
        memcpy(s->tricore->env.sfr_apu, apu, sizeof(apu));
        memcpy(s->tricore->env.sfr_apu_shadow, shadow, sizeof(shadow));
        memcpy(s->tricore->env.stm_apu, stm_apu, sizeof(stm_apu));
        memcpy(s->tricore->env.stm_apu_shadow, stm_shadow, sizeof(stm_shadow));
        if (s->tricore->reset_held) {
            cs->halted = 1;
        }
        s->krst0 = status;
        s->kernel_reset_level = reset_level;
        s->tricore->nmi_level = nmi_level;
        tc4x_ir_cpu_resync(s->ir, s->id);
    }
    g_free(work);
}

static void tc4x_cpu_kernel_reset_timer(void *opaque)
{
    TC4xCPUState *s = opaque;

    if (s->kernel_reset_cause && !s->kernel_reset_queued) {
        TC4xKernelResetWork *work = g_new(TC4xKernelResetWork, 1);

        *work = (TC4xKernelResetWork) { s, s->kernel_reset_generation };
        s->kernel_reset_queued = true;
        /* Run after the target's current instruction, holding the BQL so IRQ
         * reconnection and the wrapper's device state can be updated safely. */
        async_run_on_cpu(CPU(s->tricore), tc4x_cpu_kernel_reset_work,
                         RUN_ON_CPU_HOST_PTR(work));
    }
}

static void tc4x_cpu_secondary_start_timer(void *opaque)
{
    TC4xCPUState *s = opaque;

    if (!s->secondary_start_queued || (s->bootcon & 1)) {
        return;
    }
    s->secondary_start_queued = false;
    tc4x_cpu_start_core(s, s->boot_pc);
}

static void tc4x_cpu_request_kernel_reset(TC4xCPUState *s, uint8_t cause)
{
    s->kernel_reset_cause |= cause;
    if (!s->kernel_reset_queued && !timer_pending(s->kernel_reset_timer)) {
        /* Functional deferral, not the silicon reset-sequence duration. */
        timer_mod(s->kernel_reset_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
    }
}

static void tc4x_cpu_kernel_reset_in(void *opaque, int n, int level)
{
    TC4xCPUState *s = opaque;

    if (level && !s->kernel_reset_level) {
        tc4x_cpu_request_kernel_reset(s, 2);
    }
    s->kernel_reset_level = !!level;
}

static uint64_t tc4x_cpu_sfr_stub_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    TC4xCPUState *s = opaque;

    uint32_t reg = offset & 0xfffc;

    if ((offset >> 16) == 1 && tricore_tps_is_csfr(reg)) {
        return tricore_tps_read(&s->tricore->env, reg) >> ((offset & 3) * 8);
    }
    if ((offset >> 16) == 1 && tricore_fault_is_csfr(reg)) {
        return tricore_fault_read(&s->tricore->env, reg) >> ((offset & 3) * 8);
    }
    if ((offset >> 16) == 1 && tricore_mpu_is_csfr(reg)) {
        return tricore_mpu_read(&s->tricore->env, reg) >> ((offset & 3) * 8);
    }
    if ((offset >> 16) == 1 && reg == 0xfe14) {
        return s->tricore->env.SYSCON >> ((offset & 3) * 8);
    }
    if ((offset >> 16) == 1 && reg == 0xfe34) {
        return s->tricore->env.PPRS >> ((offset & 3) * 8);
    }
    if ((offset >> 16) == 1 && reg == 0x8108) {
        return 0xc000 >> ((offset & 3) * 8);
    }
    switch (offset) {
    case 0xD000: return s->krst0;
    case 0xD004: return s->krst1;
    case 0xD008: return 0;
    case 0x1FE08: return s->tricore->env.PC;
    case 0x1FE1C: return s->id | 0x100;
    case 0x1FE50: return s->id & 7;
    case 0x1FE60: return s->bootcon;
    default: break;
    }
    return 0;
}

static void tc4x_cpu_sfr_stub_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    TC4xCPUState *s = opaque;
    static int boot_trace = -1;
    CPUState *caller;
    CPUTriCoreState *caller_env = NULL;

    uint32_t reg = offset & 0xfffc;

    if (boot_trace == -1) {
        boot_trace = getenv("TC4X_BOOTCON_TRACE") != NULL;
    }
    caller = current_cpu;
    if (caller) {
        caller_env = cpu_env(caller);
    }
    if (boot_trace && (offset == 0x1fe08 || offset == 0x1fe60)) {
        fprintf(stderr, "BOOTTRACE target=%u off=%03" HWADDR_PRIx
                " value=%08" PRIx64 " size=%u cpu=%d pc=%08x virt_ns=%" PRId64
                " old_bootcon=%08x old_boot_pc=%08x\n",
                s->id, offset, value, size,
                caller ? caller->cpu_index : -1,
                caller_env ? caller_env->PC : 0,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                s->bootcon, s->boot_pc);
    }

    if (s->tricore->reset_held) {
        return;
    }

    if (offset >= 0xd000 && offset < 0xd00c) {
        if (size != 4 || (offset & 3)) {
            qemu_log_mask(LOG_GUEST_ERROR, "tc4x-cpu: kernel reset needs a "
                          "word access at offset 0x%" HWADDR_PRIx "\n", offset);
            return;
        }
        switch (offset) {
        case 0xd000: s->krst0 = (s->krst0 & 6) | (value & 1); break;
        case 0xd004: s->krst1 = value & 1; break;
        case 0xd008:
            if (value & 1) {
                s->krst0 &= ~6u;
            }
            break;
        }
        if (s->krst0 & s->krst1 & 1) {
            tc4x_cpu_request_kernel_reset(s, 4);
        }
        return;
    }
    if ((offset >> 16) == 1 && tricore_fault_is_csfr(reg)) {
        tricore_fault_write(&s->tricore->env, reg);
        return;
    }
    if ((offset >> 16) == 1 &&
        (tricore_mpu_is_csfr(reg) || tricore_tps_is_csfr(reg) ||
         reg == 0xfe14 || reg == 0xfe34)) {
        uint32_t old = reg == 0xfe14 ? s->tricore->env.SYSCON :
                       reg == 0xfe34 ? s->tricore->env.PPRS :
                       tricore_tps_is_csfr(reg) ?
                       tricore_tps_read(&s->tricore->env, reg) :
                       tricore_mpu_read(&s->tricore->env, reg);
        uint32_t mask = (uint32_t)MAKE_64BIT_MASK(0, size * 8) <<
                        ((offset & 3) * 8);
        uint32_t merged = (old & ~mask) |
                          ((value << ((offset & 3) * 8)) & mask);

        if (reg == 0xfe14) {
            tricore_corecon_write(&s->tricore->env, merged);
            cpu_exit(CPU(s->tricore));
        } else if (reg == 0xfe34) {
            s->tricore->env.PPRS = merged & 7;
        } else if (tricore_tps_is_csfr(reg)) {
            tricore_tps_write(&s->tricore->env, reg, merged);
        } else {
            tricore_mpu_write(&s->tricore->env, reg, merged);
        }
        return;
    }
    switch (offset) {
    case 0x1FE08:
        s->boot_pc = value & ~1U;
        if (s->bootcon & 1) {
            s->tricore->env.PC = s->boot_pc;
        }
        break;
    case 0x1FE60:
        if ((s->bootcon & 1) && !(value & 1)) {
            s->bootcon = 0;
            if (s->id && secondary_start_delay_ns > 0 &&
                (secondary_start_delay_mask & (1U << s->id))) {
                s->secondary_start_queued = true;
                timer_mod(s->secondary_start_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          secondary_start_delay_ns);
            } else {
                tc4x_cpu_start_core(s, s->boot_pc);
            }
        }
        /* BHALT is cleared by software; a write of one is ignored. */
        break;
    default:
        break;
    }
}

static int tc4x_cpu_prot_index(hwaddr offset)
{
    switch (offset & ~3ULL) {
    case 0xe080: return TRICORE_PROT_SFRE;
    case 0xe088: return TRICORE_PROT_SFRSE;
    case 0xe0c0: return TRICORE_PROT_RSTE;
    case 0xe0d8: return TRICORE_PROT_STMSE;
    default: return -1;
    }
}

static int tc4x_cpu_apu_index(hwaddr offset, bool *stm, bool *active)
{
    static const unsigned base[] = { 0xe0a0, 0xe600, 0xe0e0, 0xe720 };

    for (unsigned i = 0; i < ARRAY_SIZE(base); i++) {
        if (offset >= base[i] && offset < base[i] + 24) {
            *stm = i >= 2;
            *active = i & 1;
            return (offset - base[i]) / 4;
        }
    }
    return -1;
}

/* TC4Dx UM 4.3.10 and TC4Z PROTSPRSE/PROTDLMUSE, six application CPUs. */
static MemTxResult tc4x_cpu_apu_error(TC4xCPUState *s, hwaddr offset,
                                       MemTxAttrs attrs)
{
    tricore_cpu_apu_violation(&s->tricore->env,
        0xf8800000u + s->id * 0x40000 + offset, attrs, true);
    return MEMTX_ERROR;
}

static void tc4x_cpu_memory_config_reset(void *opaque)
{
    TC4xCPUState *s = opaque;
    static const uint32_t defaults[8] = {
        0x10000003, 0, UINT32_MAX, UINT32_MAX,
        0x00ff00ff, 0x00ff00ff, 0, 0xffffffc0,
    };

    for (unsigned kind = 0; kind < 2; kind++) {
        TC4xCpuMemoryApu *apu = &s->memory_apu[kind];

        apu->prot = 0;
        memcpy(apu->shadow, defaults, sizeof(defaults));
        if (kind == 1) {
            apu->shadow[7] = 0xdfffffc0;
        }
        for (unsigned region = 0; region < 16; region++) {
            memcpy(&apu->regions[region * 8], apu->shadow,
                   sizeof(apu->shadow));
        }
    }
    tricore_sri_tlb_flush();
}

static int tc4x_cpu_memory_config_kind(hwaddr offset)
{
    if ((offset >= 0xe008 && offset < 0xe00c) ||
        (offset >= 0xe020 && offset < 0xe040) ||
        (offset >= 0xe200 && offset < 0xe400)) {
        return 0;
    }
    if ((offset >= 0xe048 && offset < 0xe04c) ||
        (offset >= 0xe060 && offset < 0xe080) ||
        (offset >= 0xe400 && offset < 0xe600)) {
        return 1;
    }
    return -1;
}

static uint32_t tc4x_cpu_memory_config_read(TC4xCPUState *s, hwaddr offset,
                                           unsigned kind)
{
    TC4xCpuMemoryApu *apu = &s->memory_apu[kind];
    unsigned state = apu->prot & 7;

    if (offset == 0xe008 + kind * 0x40) {
        return apu->prot;
    }
    if (offset >= 0xe200) {
        return apu->regions[(offset - 0xe200 - kind * 0x200) / 4];
    }
    unsigned word = (offset - 0xe020 - kind * 0x40) / 4;

    return state >= 1 && state <= 3 ? apu->shadow[word] :
           apu->regions[((apu->prot >> 8) & 15) * 8 + word];
}

/* Only changed active permissions need a synchronous cross-CPU flush.
 * Access checks and shadow/register semantics still occur for every write. */
static bool apu_flush_counts;
static uint64_t apu_flush_changed, apu_flush_unchanged;
static void apu_flush_count_dump(void)
{
    fprintf(stderr, "APUFLUSH changed=%" PRIu64 " unchanged=%" PRIu64 "\n",
            apu_flush_changed, apu_flush_unchanged);
}
static void __attribute__((constructor)) apu_flush_count_init(void)
{
    apu_flush_counts = getenv("TC4X_APU_FLUSH_COUNTS") != NULL;
    if (apu_flush_counts) { atexit(apu_flush_count_dump); }
}
static void tc4x_cpu_memory_config_flush(bool changed)
{
    if (apu_flush_counts) {
        if (changed) { apu_flush_changed++; } else { apu_flush_unchanged++; }
    }
    if (changed) { tricore_sri_tlb_flush(); }
}

static MemTxResult tc4x_cpu_memory_config_write(TC4xCPUState *s, hwaddr offset,
                                               unsigned kind, uint32_t value,
                                               MemTxAttrs attrs)
{
    TC4xCpuMemoryApu *apu = &s->memory_apu[kind];

    if (attrs.user) {
        return MEMTX_ERROR;
    }
    if (offset == 0xe008 + kind * 0x40) {
        uint32_t old = apu->prot, next = old;
        unsigned old_state = old & 7;
        bool selector_owner = tricore_prot_unlocked(old & ~7u, attrs) ||
                              (!attrs.unspecified && attrs.secure);

        if (!tricore_prot_write(&next, value, attrs)) {
            return tc4x_cpu_apu_error(s, offset, attrs);
        }
        /* SEL is not OWEN-gated. Evaluate its owner before this write;
         * keep the selected region while locked, except when unlocking. */
        bool select = selector_owner && (old_state <= 2 || (next & 7) <= 2);

        next = (next & ~0xf00u) | (select ? value & 0xf00u : old & 0xf00u);
        if ((old_state == 1 && (next & 7) == 4) ||
            (old_state == 3 && (next & 7) == 5)) {
            uint32_t *active = &apu->regions[((next >> 8) & 15) * 8];
            bool changed = memcmp(active, apu->shadow, sizeof(apu->shadow)) != 0;
            memcpy(active, apu->shadow, sizeof(apu->shadow));
            tc4x_cpu_memory_config_flush(changed);
        }
        apu->prot = next;
        return MEMTX_OK;
    }
    if (!tricore_prot_unlocked(apu->prot, attrs)) {
        return tc4x_cpu_apu_error(s, offset, attrs);
    }
    if (offset < 0xe200) {
        unsigned word = (offset - 0xe020 - kind * 0x40) / 4;
        uint32_t mask = word < 4 ? UINT32_MAX : word < 6 ? 0x00ff00ff :
                        kind == 0 ? 0xffffffc0 : 0xdfffffc0;

        apu->shadow[word] = value & mask;
        if (!(apu->prot & 7)) {
            uint32_t *active = &apu->regions[((apu->prot >> 8) & 15) * 8 + word];
            bool changed = *active != apu->shadow[word];
            *active = apu->shadow[word];
            tc4x_cpu_memory_config_flush(changed);
        }
    }
    /* Active range fields are read-only. The permitted bus write has no effect. */
    return MEMTX_OK;
}

static bool tc4x_cpu_memory_window_valid(void *opaque, hwaddr offset,
                                        unsigned size, bool write,
                                        MemTxAttrs attrs)
{
    TC4xCpuMemoryWindow *window = opaque;

    return size == 4 && !(offset & 3) &&
           (tc4x_cpu_memory_config_kind(window->offset + offset) >= 0 ||
            ((window->offset + offset) >> 16 == 1 &&
             tricore_integrity_is_csfr((window->offset + offset) & 0xffff)));
}

static MemTxResult tc4x_cpu_memory_window_read(void *opaque, hwaddr offset,
                                              uint64_t *value, unsigned size,
                                              MemTxAttrs attrs)
{
    TC4xCpuMemoryWindow *window = opaque;
    hwaddr address = window->offset + offset;

    if (address >= 0x10000) {
        CPUTriCoreState *env = &window->cpu->tricore->env;

        *value = 0;
        if (!tricore_cpu_apu_allowed(env, false, attrs, false)) {
            return tc4x_cpu_apu_error(window->cpu, address, attrs);
        }
        *value = tricore_integrity_read(env, address & 0xffff);
        return MEMTX_OK;
    }
    *value = tc4x_cpu_memory_config_read(window->cpu, address,
                                        tc4x_cpu_memory_config_kind(address));
    return MEMTX_OK;
}

static MemTxResult tc4x_cpu_memory_window_write(void *opaque, hwaddr offset,
                                               uint64_t value, unsigned size,
                                               MemTxAttrs attrs)
{
    TC4xCpuMemoryWindow *window = opaque;
    hwaddr address = window->offset + offset;

    if (window->cpu->tricore->reset_held) {
        return MEMTX_OK;
    }
    if (address >= 0x10000) {
        CPUTriCoreState *env = &window->cpu->tricore->env;

        if (attrs.user) {
            return MEMTX_ERROR;
        }
        if (!tricore_cpu_apu_allowed(env, false, attrs, true)) {
            return tc4x_cpu_apu_error(window->cpu, address, attrs);
        }
        tricore_integrity_write(env, address & 0xffff, value);
        return MEMTX_OK;
    }
    return tc4x_cpu_memory_config_write(window->cpu, address,
                                        tc4x_cpu_memory_config_kind(address),
                                        value, attrs);
}

static const MemoryRegionOps tc4x_cpu_memory_config_ops = {
    .read_with_attrs = tc4x_cpu_memory_window_read,
    .write_with_attrs = tc4x_cpu_memory_window_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* Preserve the incoming width until accepts() rejects non-word accesses.
     * Otherwise address_space_rw would split a doubleword into valid words. */
    .valid = { .min_access_size = 1, .max_access_size = 8,
               .unaligned = true, .accepts = tc4x_cpu_memory_window_valid },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

static MemTxResult tc4x_cpu_sfr_read(void *opaque, hwaddr offset,
                                    uint64_t *value, unsigned size,
                                    MemTxAttrs attrs)
{
    TC4xCPUState *s = opaque;
    CPUTriCoreState *env = &s->tricore->env;
    int index = tc4x_cpu_prot_index(offset);
    bool stm = false, active = false;
    int apu_index = tc4x_cpu_apu_index(offset, &stm, &active);
    uint32_t *csfr = (offset >> 16) ?
                     tricore_protected_csfr(env, offset & 0xfffc) : NULL;

    *value = 0;
    /* TC1.8 volume 1, 14.5: only HRA exists without virtualization. */
    if (offset >= 0x20000) {
        return MEMTX_ERROR;
    }
    if (apu_index >= 0) {
        if (size != 4 || (offset & 3)) {
            return MEMTX_ERROR;
        }
        *value = tricore_cpu_apu_read(env, stm, apu_index, active);
        return MEMTX_OK;
    }
    if ((offset >= 0x10000 || (offset >= 0xd000 && offset < 0xd00c) ||
         (offset >= 0xfb00 && offset < 0xfc00)) &&
        !tricore_cpu_apu_allowed(env, false, attrs, false)) {
        return tc4x_cpu_apu_error(s, offset, attrs);
    }
    if (index >= 0) {
        if (size != 4 || (offset & 3)) {
            return MEMTX_ERROR;
        }
        *value = env->cpu_prot[index];
    } else if (csfr) {
        *value = *csfr >> ((offset & 3) * 8);
    } else {
        *value = tc4x_cpu_sfr_stub_read(s, offset, size);
    }
    return MEMTX_OK;
}

static MemTxResult tc4x_cpu_sfr_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size,
                                     MemTxAttrs attrs)
{
    TC4xCPUState *s = opaque;
    CPUTriCoreState *env = &s->tricore->env;
    int index = tc4x_cpu_prot_index(offset);
    bool stm = false, active = false;
    int apu_index = tc4x_cpu_apu_index(offset, &stm, &active);
    uint32_t reg = offset & 0xfffc;
    uint32_t *csfr = (offset >> 16) ?
                     tricore_protected_csfr(env, reg) : NULL;

    if (offset >= 0x20000) {
        return MEMTX_ERROR;
    }
    if (s->tricore->reset_held) {
        return MEMTX_OK;
    }
    if (apu_index >= 0) {
        unsigned prot = stm ? TRICORE_PROT_STMSE : TRICORE_PROT_SFRSE;

        if (size != 4 || (offset & 3) || attrs.user) {
            return MEMTX_ERROR;
        }
        if (!tricore_prot_unlocked(env->cpu_prot[prot], attrs)) {
            return tc4x_cpu_apu_error(s, offset, attrs);
        }
        if (!active) {
            tricore_cpu_apu_write(env, stm, apu_index, value);
        }
        /* Active APU views are hardware-owned; software uses CFG. */
        return MEMTX_OK;
    }
    if (index >= 0) {
        unsigned old_state = env->cpu_prot[index] & 7;

        if (size != 4 || (offset & 3) || attrs.user) {
            return MEMTX_ERROR;
        }
        if (!tricore_prot_write(&env->cpu_prot[index], value, attrs)) {
            return tc4x_cpu_apu_error(s, offset, attrs);
        }
        if ((index == TRICORE_PROT_SFRSE || index == TRICORE_PROT_STMSE) &&
            ((old_state == 1 && (env->cpu_prot[index] & 7) == 4) ||
             (old_state == 3 && (env->cpu_prot[index] & 7) == 5))) {
            tricore_cpu_apu_commit(env, index == TRICORE_PROT_STMSE);
        }
        return MEMTX_OK;
    }
    if (offset >= 0x10000 || (offset >= 0xd000 && offset < 0xd00c) ||
        (offset >= 0xfb00 && offset < 0xfc00)) {
        if (attrs.user) {
            return MEMTX_ERROR;
        }
        if (!tricore_cpu_apu_allowed(env, false, attrs, true)) {
            return tc4x_cpu_apu_error(s, offset, attrs);
        }
    }
    if (offset < 0xd00c && offset >= 0xd000 &&
        !tricore_prot_unlocked(env->cpu_prot[TRICORE_PROT_RSTE], attrs)) {
        return tc4x_cpu_apu_error(s, offset, attrs);
    }
    if ((offset >> 16) && tricore_csfr_prot_index(reg) >= 0) {
        if (attrs.user) {
            return MEMTX_ERROR;
        }
        if (!tricore_csfr_write_allowed(env, reg, attrs)) {
            return tc4x_cpu_apu_error(s, offset, attrs);
        }
        if (csfr) {
            uint32_t mask = (uint32_t)MAKE_64BIT_MASK(0, size * 8) <<
                            ((offset & 3) * 8);
            uint32_t merged = (*csfr & ~mask) |
                              ((value << ((offset & 3) * 8)) & mask);

            if (reg == 0xfe14) {
                tricore_corecon_write(env, merged);
                cpu_exit(CPU(s->tricore));
            } else if (reg == 0x9400) {
                tricore_compat_write(env, merged);
                cpu_exit(CPU(s->tricore));
            } else {
                *csfr = tricore_protected_csfr_value(reg, merged);
            }
            return MEMTX_OK;
        }
    }
    tc4x_cpu_sfr_stub_write(s, offset, value, size);
    return MEMTX_OK;
}

static const MemoryRegionOps tc4x_cpu_sfr_stub_ops = {
    .read_with_attrs = tc4x_cpu_sfr_read,
    .write_with_attrs = tc4x_cpu_sfr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void tc4x_cpu_prot_init_done(void *opaque, int n, int level)
{
    TC4xCPUState *s = opaque;

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(s->memory_apu); i++) {
            if (!(s->memory_apu[i].prot & 7)) {
                s->memory_apu[i].prot |= 6;
            }
        }
        for (unsigned i = 0; i < ARRAY_SIZE(s->tricore->env.cpu_prot); i++) {
            if (!(s->tricore->env.cpu_prot[i] & 7)) {
                s->tricore->env.cpu_prot[i] |= 6;
            }
        }
    }
}

static void tc4x_cpu_instance_init(Object *obj)
{
    TC4xCPUState *s = TC4X_CPU(obj);

    /* Can't init the cpu here, we don't yet know which model to use */
    memory_region_init(&s->container, obj, "tc4x_cpu-container", UINT64_MAX);
    memory_region_init(&s->local_container, obj, "tc4x_cpu-local-container",
                       UINT64_MAX);

    object_initialize_child(obj, "stm", &s->stm, TYPE_TC4X_STM);

    s->kernel_reset_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                        tc4x_cpu_kernel_reset_timer, s);
    s->secondary_start_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                            tc4x_cpu_secondary_start_timer, s);
    qdev_init_gpio_in_named(DEVICE(s), tc4x_cpu_kernel_reset_in, "kernel-reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), tc4x_cpu_prot_init_done, "prot-init", 1);

    s->fstm = qdev_init_clock_in(DEVICE(obj), "fstm", NULL, NULL, 0);
    s->fcpu = qdev_init_clock_in(DEVICE(obj), "fcpu", NULL, NULL, 0);
}

/* CPU SRAM data-read APU. Write/fetch enforcement and ECC are separate. */
static bool tc4x_cpu_ram_read_check(TC4xCPUState *s, uint32_t address,
                                   unsigned size, MemTxAttrs attrs, bool report,
                                   bool dlmu)
{
    uint32_t alias_mask = dlmu ? 0x20000000u : 0;
    uint64_t start = address & ~alias_mask;
    uint64_t end = start + size;
    uint64_t base = dlmu ? 0x90000000ULL + s->id * 512 * KiB :
                           0x70000000ULL - s->id * 0x10000000ULL;
    uint32_t bytes = dlmu ? s->dlmu_size : s->dpsr_size;
    BQL_LOCK_GUARD();

    if (!size || start < base || end > base + bytes) {
        return false;
    }
    while (start < end) {
        bool allowed = false;

        for (unsigned r = 0; r < 16; r++) {
            uint32_t *entry = &s->memory_apu[dlmu ? 1 : 0].regions[r * 8];

            if (start >= entry[6] && start < entry[7] &&
                tricore_apu_allowed(entry, attrs, false)) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            if (report) {
                /* Only DLMU comparison folds bit29; record the request. */
                uint32_t fault = (address & alias_mask) | start;

                tricore_cpu_apu_violation(&s->tricore->env, fault,
                                           attrs, false);
            }
            return false;
        }
        start = MIN(end, (start | 63) + 1);
    }
    return true;
}

bool tc4x_cpu_dlmu_read_check(TC4xCPUState *s, uint32_t address,
                              unsigned size, MemTxAttrs attrs, bool report)
{
    return tc4x_cpu_ram_read_check(s, address, size, attrs, report, true);
}

bool tc4x_cpu_dspr_read_check(TC4xCPUState *s, uint32_t address,
                              unsigned size, MemTxAttrs attrs, bool report)
{
    return tc4x_cpu_ram_read_check(s, address, size, attrs, report, false);
}

static MemTxResult tc4x_cpu_ram_read(void *opaque, hwaddr offset, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    TC4xCpuRamWindow *window = opaque;
    TC4xCPUState *s = window->cpu;
    uint8_t *ram = memory_region_get_ram_ptr(window->dlmu ? &s->dlmu : &s->dspr);

    *value = 0;
    if (!tc4x_cpu_ram_read_check(s, window->base + offset, size, attrs,
                                 true, window->dlmu)) {
        return MEMTX_ERROR;
    }
    for (unsigned n = 0; n < size; n++) {
        *value |= (uint64_t)ram[offset + n] << (n * 8);
    }
    return MEMTX_OK;
}

static MemTxResult tc4x_cpu_ram_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    TC4xCpuRamWindow *window = opaque;
    TC4xCPUState *s = window->cpu;
    AddressSpace *internal = window->dlmu ? &s->dlmu_internal_as : &s->dspr_internal_as;
    uint8_t bytes[8];

    /* Preserve existing writes while write-denial response is being checked.
     * Use the backing RAM's address space for dirty tracking and TB coherence. */
    for (unsigned n = 0; n < size; n++) {
        bytes[n] = value >> (n * 8);
    }
    return address_space_write(internal, offset, attrs, bytes, size);
}

static const MemoryRegionOps tc4x_cpu_ram_ops = {
    .read_with_attrs = tc4x_cpu_ram_read,
    .write_with_attrs = tc4x_cpu_ram_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

bool tc4x_cpu_ram_is_window(MemoryRegion *mr)
{
    return mr->ops == &tc4x_cpu_ram_ops;
}

static void tc4x_cpu_pspr_alias_update(void *opaque)
{
    TC4xCPUState *s = opaque;
    bool enabled = !(s->tricore->env.COMPAT & (1u << 5));
    BQL_LOCK_GUARD();

    /* All views share the original RAMBlock. Commit as one topology change
     * so remote cores and the local fetch/data paths see the same switch. */
    memory_region_transaction_begin();
    for (unsigned i = 0; i < 7; i++) {
        memory_region_set_enabled(&s->pspr_global_mirror[i], enabled);
        memory_region_set_enabled(&s->pspr_local_mirror[i], enabled);
    }
    memory_region_transaction_commit();
}

static void tc4x_cpu_realize(DeviceState *dev, Error **errp)
{
    TC4xCPUState *s = TC4X_CPU(dev);
    Error *err = NULL;

    if (!s->board_memory) {
        error_setg(errp, "memory property was not set");
        return;
    }

    /* fcpu must be connected; fstm is optional */
    if (!clock_has_source(s->fcpu)) {
        error_setg(errp, "tricore: fcpu must be connected");
        return;
    }
    if (!clock_has_source(s->fstm)) {
        error_setg(errp, "tricore: fstm must be connected");
        return;
    }

    memory_region_init_alias(&s->board_memory_alias, OBJECT(s),
                             "tc4x-board-memory", s->board_memory, 0,
                             memory_region_size(s->board_memory));
    memory_region_add_subregion_overlap(&s->local_container, 0,
                                        &s->board_memory_alias, -1);

    s->tricore = TRICORE_CPU(
        object_new_with_props(s->cpu_type, OBJECT(s), "cpu", &err, NULL));
    if (err != NULL) {
        error_propagate(errp, err);
        return;
    }
    /* Nested CPUs must have stable distinct indices; migration registration
     * uses this value to distinguish the per-core CPU state streams. */
    CPU(s->tricore)->cpu_index = s->id;

    object_property_set_link(OBJECT(s->tricore), "memory",
                             OBJECT(&s->local_container), &error_abort);
    object_property_set_link(OBJECT(s->tricore), "ir", OBJECT(s->ir),
                             &error_abort);
    object_property_set_bool(OBJECT(s->tricore), "start-powered-off",
                             s->start_powered_off, &error_abort);
    /* TODO: Connect STM for TC1.8 csfr */
    qdev_connect_clock_in(DEVICE(s->tricore), "fcpu", s->fcpu);

    if (!qdev_realize(DEVICE(s->tricore), NULL, errp)) {
        return;
    }
    memory_region_init(&s->debug_container, OBJECT(s),
                       "tc4x-debug-container", UINT64_MAX);
    memory_region_init_alias(&s->debug_memory_alias, OBJECT(s),
                             "tc4x-debug-memory", &s->local_container,
                             0, UINT64_MAX);
    memory_region_add_subregion_overlap(&s->debug_container, 0,
                                        &s->debug_memory_alias, -1);
    cpu_address_space_init(CPU(s->tricore), 1, "cpu-debug-memory",
                           &s->debug_container);
    s->tricore->has_debug_memory = true;
    s->tricore->env.CORE_ID = s->id;
    s->bootcon = s->start_powered_off;
    qemu_register_reset(tc4x_cpu_reset, s);
    /* Application/System reset clears configuration. Kernel reset only calls
     * tc4x_cpu_reset and therefore leaves these protection domains intact. */
    qemu_register_reset(tc4x_cpu_memory_config_reset, s);

    qdev_connect_clock_in(DEVICE(&s->stm), "fstm", s->fstm);
    s->stm.owner_cpu = CPU(s->tricore);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->stm), errp)) {
        return;
    }
    memory_region_add_subregion(
        &s->container, 0xF8800000 + (0x40000 * s->id),
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->stm), 0));

    memory_region_init_io(&s->sfr_stub, OBJECT(s), &tc4x_cpu_sfr_stub_ops, s,
                          "tc4x_cpu_sfr_stub", 0x40000);
    memory_region_add_subregion_overlap(&s->container,
                                        0xF8800000 + (0x40000 * s->id),
                                        &s->sfr_stub, -100);

    /* Separate windows retain the original width rules for all other SFRs. */
    static const unsigned offsets[] = { 0xe008, 0xe020, 0xe048, 0xe060,
                                        0xe200, 0xe400, 0x19020, 0x19210 };
    static const unsigned sizes[] = { 8, 32, 8, 32, 512, 512, 8, 8 };
    for (unsigned i = 0; i < ARRAY_SIZE(offsets); i++) {
        TC4xCpuMemoryWindow *window = &s->memory_config_windows[i];

        window->cpu = s;
        window->offset = offsets[i];
        memory_region_init_io(&window->mmio, OBJECT(s),
                              &tc4x_cpu_memory_config_ops, window,
                              offsets[i] >= 0x10000 ? "tc4x-cpu-integrity" :
                              "tc4x-cpu-memory-config", sizes[i]);
        memory_region_add_subregion_overlap(&s->container,
            0xf8800000ULL + s->id * 0x40000 + offsets[i], &window->mmio, 0);
    }

    sysbus_pass_irq(SYS_BUS_DEVICE(dev), SYS_BUS_DEVICE(&s->stm));
    qdev_pass_gpios(DEVICE(s->tricore), dev, "tricore.irq");
    qdev_pass_gpios(DEVICE(s->tricore), dev, "tricore.nmi");

    char *pflashname = g_strdup_printf("CPU%d_PFLASH", s->id);
    memory_region_init_ram(&s->pflash, NULL, pflashname, s->pflash_size, errp);
    free(pflashname);
    if (*errp) {
        return;
    }
    memset(memory_region_get_ram_ptr(&s->pflash), 0xff, s->pflash_size);
    if (s->pflash_offset == UINT32_MAX) {
        s->pflash_offset = s->id * TC4X_PFLASH_STRIDE;
    }
    memory_region_add_subregion(
        &s->container, TC4X_PFLASH_C_BASE + s->pflash_offset,
        &s->pflash);
    char *pflash_alias_name = g_strdup_printf("CPU%d_PFLASH_ALIAS", s->id);
    memory_region_init_alias(&s->pflash_alias, OBJECT(s), pflash_alias_name,
                             &s->pflash, 0, s->pflash_size);
    free(pflash_alias_name);
    memory_region_add_subregion(
        &s->container, TC4X_PFLASH_NC_BASE + s->pflash_offset,
        &s->pflash_alias);

    char *dsprname = g_strdup_printf("CPU%d_DSPR", s->id);
    memory_region_init_ram(&s->dspr, NULL, dsprname, s->dpsr_size, errp);
    free(dsprname);
    if (*errp) {
        return;
    }
    if (s->native_dspr) {
        TC4xCpuRamWindow *window = &s->dspr_window;

        address_space_init(&s->dspr_internal_as, &s->dspr, "tc4x-dspr-internal");
        s->dspr_internal_as_initialized = true;
        window->cpu = s;
        window->base = 0x70000000u - s->id * 0x10000000u;
        window->dlmu = false;
        memory_region_init_io(&window->mmio, OBJECT(s), &tc4x_cpu_ram_ops,
                              window, "tc4x-dspr-sri", s->dpsr_size);
        memory_region_add_subregion(&s->container, window->base, &window->mmio);
    } else {
        memory_region_add_subregion(&s->container,
                                    0x70000000 - s->id * 0x10000000, &s->dspr);
    }
    memory_region_init_alias(&s->dspr_local, OBJECT(s), "dspr-local",
                             &s->dspr, 0, s->dpsr_size);
    memory_region_add_subregion(&s->local_container, 0xD0000000,
                                &s->dspr_local);
    /* A core's own DSPR is a local DMI target even when software uses its
     * global SRI address. Other cores and bus masters continue to use the
     * protected SRI window in container. */
    memory_region_init_alias(&s->dspr_global_local, OBJECT(s),
                             "dspr-global-local", &s->dspr, 0, s->dpsr_size);
    memory_region_add_subregion(&s->local_container,
                                0x70000000 - s->id * 0x10000000,
                                &s->dspr_global_local);

    char *psprname = g_strdup_printf("CPU%d_PSPR", s->id);
    memory_region_init_ram(&s->pspr, NULL, psprname, 64 * KiB, errp);
    free(psprname);
    if (*errp) {
        return;
    }
    memory_region_add_subregion(&s->container,
                                0x70100000 - (s->id * 0x10000000), &s->pspr);
    memory_region_init_alias(&s->pspr_local, OBJECT(s), "pspr-local",
                             &s->pspr, 0, 64 * KiB);
    memory_region_add_subregion(&s->local_container, 0xC0000000,
                                &s->pspr_local);
    if (s->native_pspr_alias) {
        for (unsigned i = 0; i < 7; i++) {
            hwaddr offset = (i + 1) * 128 * KiB;

            /* 128 KiB is the mirror stride, not the physical RAM size.
             * The unmapped PCACHE extension remains a hole in each slot. */
            memory_region_init_alias(&s->pspr_global_mirror[i], OBJECT(s),
                "pspr-global-mirror", &s->pspr, 0, 64 * KiB);
            memory_region_set_enabled(&s->pspr_global_mirror[i], false);
            memory_region_add_subregion(&s->container,
                0x70100000ULL - s->id * 0x10000000ULL + offset,
                &s->pspr_global_mirror[i]);
            memory_region_init_alias(&s->pspr_local_mirror[i], OBJECT(s),
                "pspr-local-mirror", &s->pspr, 0, 64 * KiB);
            memory_region_set_enabled(&s->pspr_local_mirror[i], false);
            memory_region_add_subregion(&s->local_container,
                0xc0000000ULL + offset, &s->pspr_local_mirror[i]);
        }
        s->tricore->compat_opaque = s;
        s->tricore->compat_changed = tc4x_cpu_pspr_alias_update;
        tc4x_cpu_pspr_alias_update(s);
    }

    if (s->dlmu_size > 0) {
        char *dlmuname = g_strdup_printf("CPU%d_DLMU", s->id);
        memory_region_init_ram(&s->dlmu, NULL, dlmuname, s->dlmu_size, errp);
        free(dlmuname);
        if (*errp) {
            return;
        }
        if (s->native_dlmu) {
            address_space_init(&s->dlmu_internal_as, &s->dlmu,
                               "tc4x-dlmu-internal");
            s->dlmu_internal_as_initialized = true;
            for (unsigned alias = 0; alias < 2; alias++) {
                TC4xCpuRamWindow *window = &s->dlmu_window[alias];

                window->cpu = s;
                window->dlmu = true;
                window->base = 0x90000000u + s->id * 512 * KiB +
                               alias * 0x20000000u;
                memory_region_init_io(&window->mmio, OBJECT(s),
                                      &tc4x_cpu_ram_ops, window,
                                      "tc4x-dlmu-sri", s->dlmu_size);
                memory_region_add_subregion(&s->container, window->base,
                                            &window->mmio);
            }
        } else {
            memory_region_add_subregion(&s->container,
                0x90000000 + s->id * 512 * KiB, &s->dlmu);
            memory_region_init_alias(&s->dlmu_uncached, OBJECT(s),
                                    "dlmu-uncached", &s->dlmu, 0, s->dlmu_size);
            memory_region_add_subregion(&s->container,
                0xb0000000 + s->id * 512 * KiB, &s->dlmu_uncached);
        }
    }

    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->container);
}

static const Property tc4x_cpu_properties[] = {
    DEFINE_PROP_BOOL("native-dlmu", TC4xCPUState, native_dlmu, false),
    DEFINE_PROP_BOOL("native-dspr", TC4xCPUState, native_dspr, false),
    DEFINE_PROP_BOOL("native-pspr-alias", TC4xCPUState, native_pspr_alias, false),
    DEFINE_PROP_STRING("cpu-type", TC4xCPUState, cpu_type),
    DEFINE_PROP_UINT8("cpu-id", TC4xCPUState, id, 0),
    DEFINE_PROP_LINK("memory", TC4xCPUState, board_memory, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_LINK("ir", TC4xCPUState, ir, TYPE_TC4X_IR, TC4xIRState *),
    DEFINE_PROP_BOOL("start-powered-off", TC4xCPUState, start_powered_off,
                     false),
    DEFINE_PROP_UINT32("dspr-size", TC4xCPUState, dpsr_size, 240 * KiB),
    DEFINE_PROP_UINT32("dlmu-size", TC4xCPUState, dlmu_size, 512 * KiB),
    DEFINE_PROP_UINT32("pflash-size", TC4xCPUState, pflash_size, 4 * MiB),
    DEFINE_PROP_UINT32("pflash-offset", TC4xCPUState, pflash_offset, UINT32_MAX),
    DEFINE_PROP_UINT32("reset-vector", TC4xCPUState, reset_pc, 0xA0000000),
};

static int tc4x_cpu_post_load(void *opaque, int version_id)
{
    TC4xCPUState *s = opaque;

    tricore_sri_tlb_flush();
    if ((s->krst0 & ~7u) || (s->krst1 & ~1u) || (s->kernel_reset_cause & ~6u)) {
        return -EINVAL;
    }
    if (s->krst0 & s->krst1 & 1) {
        s->kernel_reset_cause |= 4;
    }
    if (s->kernel_reset_cause) {
        timer_mod(s->kernel_reset_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
    }
    if (s->tricore && tricore_has_feature(&s->tricore->env, TRICORE_FEATURE_18)) {
        /* This register is already in the legacy migration stream. */
        s->tricore->boot_halted = !!(s->bootcon & 1);
        if (s->tricore->boot_halted || s->tricore->reset_held) {
            CPU(s->tricore)->halted = 1;
        }
    }
    /* Only cores that were running at save time may be resumed.  A powered-
     * off secondary core must remain halted on the incoming VM. */
    if (s->tricore && s->migration_running && !s->tricore->boot_halted &&
        !s->tricore->reset_held) {
        CPU(s->tricore)->halted = 0;
        cpu_resume(CPU(s->tricore));
        qemu_cpu_kick(CPU(s->tricore));
    }
    return 0;
}

static int tc4x_cpu_pre_save(void *opaque)
{
    TC4xCPUState *s = opaque;
    s->migration_running = s->tricore && !CPU(s->tricore)->halted;
    return 0;
}

static int tc4x_cpu_pre_load(void *opaque)
{
    TC4xCPUState *s = opaque;

    /* Older streams did not implement these registers. No post-load INIT
     * pulse: it would change an explicitly migrated Init state. */
    tc4x_cpu_memory_config_reset(s);

    timer_del(s->kernel_reset_timer);
    timer_del(s->secondary_start_timer);
    s->secondary_start_queued = false;
    s->kernel_reset_generation++;
    s->kernel_reset_cause = 0;
    s->kernel_reset_queued = s->kernel_reset_level = false;
    return 0;
}

static bool tc4x_cpu_kernel_reset_needed(void *opaque)
{
    TC4xCPUState *s = opaque;

    return s->kernel_reset_cause || s->kernel_reset_level;
}

static const VMStateDescription vmstate_tc4x_cpu_kernel_reset = {
    .name = "tc4x_cpu/kernel-reset", .version_id = 1, .minimum_version_id = 1,
    .needed = tc4x_cpu_kernel_reset_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(kernel_reset_cause, TC4xCPUState),
        VMSTATE_BOOL(kernel_reset_level, TC4xCPUState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_tc4x_cpu_memory_apu = {
    .name = "tc4x_cpu/memory-apu", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(prot, TC4xCpuMemoryApu),
        VMSTATE_UINT32_ARRAY(regions, TC4xCpuMemoryApu, 128),
        VMSTATE_UINT32_ARRAY(shadow, TC4xCpuMemoryApu, 8),
        VMSTATE_END_OF_LIST()
    },
};

static bool tc4x_cpu_memory_config_needed(void *opaque)
{
    return true;
}

static const VMStateDescription vmstate_tc4x_cpu_memory_config = {
    .name = "tc4x_cpu/memory-config", .version_id = 1, .minimum_version_id = 1,
    .needed = tc4x_cpu_memory_config_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(memory_apu, TC4xCPUState, 2, 0,
                             vmstate_tc4x_cpu_memory_apu, TC4xCpuMemoryApu),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_tc4x_cpu = {
    .name = "tc4x_cpu",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = tc4x_cpu_pre_save,
    .pre_load = tc4x_cpu_pre_load,
    .post_load = tc4x_cpu_post_load,
    .fields = (const VMStateField[]){ VMSTATE_CLOCK(fstm, TC4xCPUState),
                                      VMSTATE_CLOCK(fcpu, TC4xCPUState),
                                      VMSTATE_UINT32(bootcon, TC4xCPUState),
                                      VMSTATE_UINT32(boot_pc, TC4xCPUState),
                                      VMSTATE_UINT32(krst0, TC4xCPUState),
                                      VMSTATE_UINT32(krst1, TC4xCPUState),
                                      VMSTATE_UINT8(migration_running, TC4xCPUState),
                                      VMSTATE_END_OF_LIST() },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_tc4x_cpu_kernel_reset,
        &vmstate_tc4x_cpu_memory_config, NULL
    },
};

static void tc4x_cpu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = tc4x_cpu_realize;
    dc->vmsd = &vmstate_tc4x_cpu;
    device_class_set_props(dc, tc4x_cpu_properties);
}

static void tc4x_cpu_finalize(Object *obj)
{
    TC4xCPUState *s = TC4X_CPU(obj);

    if (s->dlmu_internal_as_initialized) {
        address_space_destroy(&s->dlmu_internal_as);
    }
    if (s->dspr_internal_as_initialized) {
        address_space_destroy(&s->dspr_internal_as);
    }
    timer_free(s->kernel_reset_timer);
    timer_free(s->secondary_start_timer);
}

static const TypeInfo tc4x_cpu_info = {
    .name = TYPE_TC4X_CPU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xCPUState),
    .instance_init = tc4x_cpu_instance_init,
    .instance_finalize = tc4x_cpu_finalize,
    .class_init = tc4x_cpu_class_init,
};

static void tc4x_cpu_reset(void *opaque)
{
    TC4xCPUState *s = opaque;

    timer_del(s->kernel_reset_timer);
    timer_del(s->secondary_start_timer);
    s->secondary_start_queued = false;
    s->kernel_reset_generation++;
    s->kernel_reset_cause = 0;
    s->kernel_reset_queued = s->kernel_reset_level = false;
    cpu_reset(CPU(s->tricore));
    s->tricore->env.CORE_ID = s->id;
    s->tricore->env.PC = s->reset_pc;
    s->boot_pc = s->reset_pc;
    s->bootcon = s->start_powered_off;
    s->krst0 = s->krst1 = 0;
    /* A global reset restores the boot state during hold. SMM applies the
     * final permanent-reset line during exit, after every CPU was reset. */
    CPU(s->tricore)->halted = s->start_powered_off;
}

void tc4x_cpu_load_kernel(TC4xCPUState *cpu, const char *kernel_filename,
                          hwaddr mem_base, int mem_size)
{
    ssize_t image_size;
    uint64_t entry = cpu->reset_pc;
    AddressSpace *as;
    CPUState *cs = CPU(cpu->tricore);
    CPUTriCoreState *s = &cpu->tricore->env;

    as = cpu_get_address_space(cs, 0);

    if (kernel_filename) {
        g_autofree char *lower_name = g_ascii_strdown(kernel_filename, -1);

        image_size =
            load_elf_as(kernel_filename, NULL, NULL, NULL, &entry, NULL, NULL,
                        NULL, ELFDATA2LSB, EM_TRICORE, 1, 0, as);
        if (image_size == ELF_LOAD_NOT_ELF) {
            image_size = load_targphys_hex_as(kernel_filename, &entry, as);
            if (image_size < 0 &&
                !g_str_has_suffix(lower_name, ".hex") &&
                !g_str_has_suffix(lower_name, ".ihex")) {
                image_size = load_image_targphys_as(kernel_filename, mem_base,
                                                    mem_size, as, NULL);
                entry = mem_base;
            }
        }
        if (image_size < 0) {
            error_report("Could not load kernel '%s'", kernel_filename);
            exit(1);
        }
    }

    cpu->reset_pc = entry;
    cpu->boot_pc = entry;
    s->PC = entry;
}

void tc4x_cpu_start_core(TC4xCPUState *cpu, hwaddr entry)
{
    CPUState *cs;

    if (!cpu || !cpu->tricore || cpu->tricore->reset_held) {
        return;
    }

    cs = CPU(cpu->tricore);
    cpu->tricore->env.PC = entry;
    cpu->tricore->boot_halted = false;
    cpu->bootcon = 0;
    cs->halted = 0;
    qemu_log_mask(CPU_LOG_EXEC, "tc4x: starting CPU%u at PC 0x%08" PRIx64 "\n",
                  cpu->id, (uint64_t)entry);
    cpu_resume(cs);
}

void tc4x_cpu_set_reset_hold(TC4xCPUState *cpu, bool level)
{
    TriCoreCPU *core = cpu->tricore;
    CPUState *cs = CPU(core);

    /* The global reset hold phase already restored the normal boot state.
     * A low migration line must not override a restored idle CPU state. */
    core->reset_held = level;
    if (level) {
        cs->halted = 1;
        qemu_cpu_kick(cs);
    }
}


static void tc4x_cpu_register_types(void)
{
    type_register_static(&tc4x_cpu_info);
}

type_init(tc4x_cpu_register_types)
