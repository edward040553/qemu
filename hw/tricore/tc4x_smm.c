/*
 * TC4Z SMM: system/application reset routing and double-SMU reset handling.
 * Register fields follow TC4ZxA SFRs and IfxSmmRst_TriggerRstCfgType.
 * PROT/APU checks cover the modeled reset and configuration registers.
 * Reset pins and power transitions are not implemented.
 * Application reset preserves modeled clock, STM and DMA TIME state.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "target/tricore/boot-failure-trace.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/tricore/tc4x_smm.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/runstate.h"
#include "system/address-spaces.h"
#include "exec/memattrs.h"
#include "qemu/error-report.h"

#define SMM_DWR (1u << 21)

static void smm_request_reset(TC4xSmmState *s, uint32_t trigger, bool application)
{
    if (s->permanent_reset) {
        return;
    }
    /* Latch the reset-domain selection before any device reset hold runs.
     * Further requests may widen, but must not undo, an asserted reset. */
    s->debug_retention = s->ocds_enabled &&
                         (!s->pending_triggers || s->debug_retention);
    /* A pending System Reset takes precedence over an Application Reset. */
    s->application_reset = application &&
                           (!s->pending_triggers || s->application_reset);
    s->pending_triggers |= trigger;
    if (getenv("TC49_DIAG")) {
        CPUState *cs = current_cpu;
        CPUTriCoreState *env = cs ? cpu_env(cs) : NULL;

        error_report("tc4x-smm: reset trigger=%08x app=%d cpu=%d pc=0x%08x "
                     "trigctrl0=%08x trigctrl1=%08x smu_status=%08x",
                     trigger, (int)application, cs ? cs->cpu_index : -1,
                     env ? env->PC : 0, s->trigctrl[0], s->trigctrl[1],
                     s->smu_reset_status[0]);
        if (env) {
            uint32_t pcxi = env->PCXI;

            error_report("tc4x-smm:   pcxi=0x%08x psw=0x%08x", pcxi,
                         env->PSW);

            for (unsigned frame = 0; frame < 12 && (pcxi & 0xfffffu); frame++) {
                hwaddr csa = ((pcxi & 0xf0000u) << 12) |
                             ((pcxi & 0xffffu) << 6);
                uint32_t words[16];

                /* PCXI uses the local segment; the model maps it at
                 * 0xDxxxxxxx. */
                csa = (csa & 0x0fffffffu) | 0xd0000000u;
                bool lower = ((pcxi >> 30) & 1) == 0;

                if (cpu_memory_rw_debug(cs, csa, (uint8_t *)words,
                                        sizeof(words), 0) != 0) {
                    break;
                }
                error_report("tc4x-smm:   frame%u %s ret1=0x%08x "
                             "ret3=0x%08x",
                             frame, lower ? "lower" : "upper",
                             words[1], words[3]);
                pcxi = words[0];
            }
        }
    }
    tricore_boot_failure_trace(current_cpu, "smm-request", trigger);
    qemu_set_irq(s->warm_reset, 1);
    qemu_set_irq(s->application_reset_out, s->application_reset);
    qemu_set_irq(s->debug_retention_out, s->debug_retention);
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    tricore_boot_failure_trace(current_cpu, "smm-requested", trigger);
}

static void smm_ocds_enable(void *opaque, int n, int level)
{
    TC4xSmmState *s = opaque;

    s->ocds_enabled = !!level;
    qemu_set_irq(s->ocds_enable_out, s->ocds_enabled);
}

static void smm_pending_reset(void *opaque)
{
    TC4xSmmState *s = opaque;

    if (s->pending_triggers || s->software_reset) {
        smm_request_reset(s, s->pending_triggers, s->application_reset);
    }
}

static void smm_smu_reset(void *opaque, int n, int level)
{
    TC4xSmmState *s = opaque;
    bool rising = level && !(s->smu_level & (1u << n));
    unsigned kind = (s->trigctrl[0] >> (9 + 3 * n)) & 7;

    s->smu_level = (s->smu_level & ~(1u << n)) | (!!level << n);
    if (rising) {
        unsigned shift = 10 * (n % 2);
        uint32_t source = s->smu ? tc4x_smu_reset_alarm(s->smu, n) : 0;
        uint32_t pair = (source & 0x1f) | (((source >> 8) & 0x1f) << 5);

        /* Capture the last SMU request independently of its SMM enable. */
        s->smu_reset_status[n / 2] =
            (s->smu_reset_status[n / 2] & ~(0x3ffu << shift)) | (pair << shift);
        if (getenv("TC49_DIAG")) {
            error_report("tc4x-smm: smu reset input %u kind=%u source=%08x "
                         "pair=%08x", n, kind, source, pair);
        }
        if ((n & 1) && kind == 1) {
            smm_request_reset(s, 1u << (4 + n), false);
        } else if (!(n & 1) && kind == 2) {
            if (!s->permanent_reset) {
                s->double_reset_pending |= s->smu_reset_seen;
                s->smu_reset_seen = true;
                smm_request_reset(s, 1u << (4 + n), true);
            }
        } else if (kind >= 3 && kind <= 6) {
            qemu_irq_pulse(s->reset_group[kind - 3]);
        } else if (kind) {
            bool reserved = kind == 7 || ((n & 1) ? kind == 2 : kind == 1);

            qemu_log_mask(reserved ? LOG_GUEST_ERROR : LOG_UNIMP,
                          "tc4x-smm: SMU reset input %d type %u %s\n", n, kind,
                          reserved ? "reserved" : "not implemented");
        }
    }
}

static void smm_update_stm_enables(TC4xSmmState *s)
{
    for (unsigned n = 0; n < ARRAY_SIZE(s->stm_enable); n++) {
        unsigned kind = (s->trigctrl[1] >> (3 * n)) & 7;

        qemu_set_irq(s->stm_enable[n], kind >= 1 && kind <= 6);
    }
}

static void smm_stm_reset(void *opaque, int n, int level)
{
    TC4xSmmState *s = opaque;
    bool rising = level && !(s->stm_level & (1u << n));
    unsigned kind = (s->trigctrl[1] >> (3 * n)) & 7;

    s->stm_level = (s->stm_level & ~(1u << n)) | (!!level << n);
    if (!rising) {
        return;
    }
    if (kind == 1 || kind == 2) {
        if (getenv("TC49_DIAG")) {
            error_report("tc4x-smm: stm%u watchdog reset kind=%u", n, kind);
        }
        smm_request_reset(s, 1u << (10 + n), kind == 2);
    } else if (kind >= 3 && kind <= 6) {
        qemu_irq_pulse(s->reset_group[kind - 3]);
    } else if (kind == 7) {
        qemu_log_mask(LOG_GUEST_ERROR, "tc4x-smm: STM%d reset type 7 reserved\n",
                      n);
    }
}

static bool smm_is_accen(hwaddr offset)
{
    return offset >= 0x18 && offset < 0x50 &&
           ((offset - 0x18) & 0x1f) < 0x18;
}

static uint32_t *smm_prot(TC4xSmmState *s, hwaddr off)
{
    switch (off) {
    case 0xc: case 0x10: return &s->prot[(off - 0xc) / 4];
    case 0x14: return &s->prot_cs[0];
    case 0x58: return &s->prot_cs[1];
    default: return NULL;
    }
}

static bool smm_access_allowed(TC4xSmmState *s, hwaddr off,
                               MemTxAttrs attrs, bool write)
{
    /* TC4Dx UM Table 1649: PROT/APU configuration reads are unrestricted.
     * The APU configuration itself is protected by SE or CSE, not by the
     * APU whose permissions it programs. */
    if (smm_prot(s, off)) {
        return !write || !attrs.user;
    }
    if (smm_is_accen(off)) {
        return !write || (!attrs.user && tricore_prot_unlocked(
            off < 0x38 ? s->prot[1] : s->prot_cs[0], attrs));
    }
    switch (off) {
    case 0x8: case 0x120: case 0x124:
        return !write && tricore_apu_allowed(s->accen, attrs, false);
    case 0xfc: case 0x100: case 0x104: case 0x108:
        return !write; /* U / BE, independently of the APU. */
    case 0x11c:
        return tricore_apu_allowed(&s->accen[8], attrs, write) &&
               (!write || (!attrs.user &&
                           tricore_prot_unlocked(s->prot_cs[1], attrs)));
    case 0xc0: case 0x110: case 0x114: case 0x118: case 0x128:
        return tricore_apu_allowed(s->accen, attrs, write) &&
               (!write || (!attrs.user &&
                           tricore_prot_unlocked(s->prot[0], attrs)));
    case 0x154:
        return !write || (!attrs.user &&
                         tricore_apu_allowed(s->accen, attrs, true) &&
                         tricore_prot_unlocked(s->prot[0], attrs));
    default:
        /* Unimplemented power/pad registers keep their existing stub
         * behavior; this does not claim protection of the entire SMM. */
        return true;
    }
}

static uint32_t smm_read_reg(TC4xSmmState *s, hwaddr offset)
{
    uint32_t *prot = smm_prot(s, offset);

    if (prot) {
        return *prot;
    }
    if (smm_is_accen(offset)) {
        return s->accen[(offset - 0x18) / 4];
    }
    switch (offset) {
    case 8: return 0x00c5c013;
    case 0xc0: case 0x110: return 0;
    case 0xfc: return s->warmtrig;
    case 0x100: return s->warmtrigh;
    case 0x104: return s->rststat;
    case 0x108: return s->rststath;
    case 0x114: case 0x118: case 0x11c:
        return s->trigctrl[(offset - 0x114) / 4];
    case 0x120: case 0x124: return s->smu_reset_status[(offset - 0x120) / 4];
    case 0x128: return s->usrinfo;
    case 0x154: return s->protinit;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-smm: read offset 0x%" HWADDR_PRIx
                      " not implemented\n", offset);
        return 0;
    }
}

static MemTxResult smm_read(void *opaque, hwaddr offset, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    if (!smm_access_allowed(opaque, offset & ~3ULL, attrs, false)) {
        return MEMTX_ERROR;
    }
    *value = smm_read_reg(opaque, offset & ~3ULL) >> ((offset & 3) * 8);
    return MEMTX_OK;
}

static MemTxResult smm_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    TC4xSmmState *s = opaque;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;

    value <<= shift;
    offset &= ~3ULL;

    if (!smm_access_allowed(s, offset, attrs, true)) {
        return MEMTX_ERROR;
    }
    uint32_t *prot = smm_prot(s, offset);
    if (prot) {
        uint32_t merged = (*prot & ~lanes) | (value & lanes);

        return tricore_prot_write(prot, merged, attrs) ? MEMTX_OK : MEMTX_ERROR;
    }
    if (smm_is_accen(offset)) {
        static const uint32_t masks[] = {
            UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
        };
        unsigned i = (offset - 0x18) / 4;
        uint32_t mask = lanes & masks[i % 8];
        s->accen[i] = (s->accen[i] & ~mask) | (value & mask);
        return MEMTX_OK;
    }
    switch (offset) {
    case 0xc0:
        if ((value & 2) && !s->permanent_reset) {
            unsigned kind = (s->trigctrl[0] >> 24) & 7;
            if (kind == 1 || kind == 2) {
                s->software_reset = true;
                smm_request_reset(s, 1u << 9, kind == 2);
            } else if (kind >= 3 && kind <= 6) {
                qemu_irq_pulse(s->reset_group[kind - 3]);
            } else if (kind) {
                qemu_log_mask(LOG_UNIMP, "tc4x-smm: reset type %u "
                              "not implemented\n", kind);
            }
        }
        break;
    case 0xfc: case 0x100: case 0x104: case 0x108:
    case 0x120: case 0x124:
        break;
    case 0x110:
        if (value & 1) {
            s->rststat = s->rststath = 0;
            /* DWR survives status clear; only cold power-on clears it. */
            s->warmtrig &= SMM_DWR;
            s->warmtrigh &= SMM_DWR;
        }
        if (value & (1u << 16)) {
            s->smu_reset_status[0] = s->smu_reset_status[1] = 0;
            s->smu_reset_seen = false;
        }
        break;
    case 0x114:
        s->trigctrl[0] = ((s->trigctrl[0] & ~lanes) | value) & 0xc71fffff;
        break;
    case 0x118:
        s->trigctrl[1] = ((s->trigctrl[1] & ~lanes) | value) & 0x3ffff;
        smm_update_stm_enables(s);
        break;
    case 0x11c:
        s->trigctrl[2] = ((s->trigctrl[2] & ~lanes) | value) & 7;
        break;
    case 0x128:
        s->usrinfo = (s->usrinfo & ~lanes) | value;
        break;
    case 0x154:
        /* Functional rising-edge event. Migrated PROT states already
         * contain its effect, so no event is replayed at post-load. */
        if (!s->protinit && (value & 0x10000)) {
            s->protinit = 0x10000;
            qemu_irq_pulse(s->peripheral_init_done);
        }
        for (unsigned i = 0; i < ARRAY_SIZE(s->prot_init); i++) {
            qemu_set_irq(s->prot_init[i], !!s->protinit);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-smm: write offset 0x%" HWADDR_PRIx
                      " value 0x%" PRIx64 " not implemented\n", offset, value);
        break;
    }
    return MEMTX_OK;
}

static void smm_reset_hold(Object *obj, ResetType type)
{
    TC4xSmmState *s = TC4X_SMM(obj);
    bool warm = s->software_reset || s->pending_triggers;

    timer_del(s->reset_timer);
    if (s->software_reset || s->pending_triggers) {
        uint32_t triggers = s->pending_triggers | (s->software_reset ? 1u << 9 : 0);

        if (s->application_reset && s->double_reset_pending) {
            s->permanent_reset = true;
            triggers |= SMM_DWR;
        }
        if (!s->application_reset) {
            s->smu_reset_seen = false;
        }
        s->rststat |= 1U << (s->application_reset ? 5 : 4);
        if (!s->debug_retention) {
            s->rststat |= 1U << 6; /* DBGRST accompanies OEN-disabled resets. */
        }
        s->rststath = s->rststat & -s->rststat;
        s->warmtrig |= triggers;
        s->warmtrigh = triggers;
    } else {
        /* Initial machine reset and external QMP reset model cold power-on. */
        s->usrinfo = 0;
        s->rststat = s->rststath = 1U << 2;
        s->warmtrig = s->warmtrigh = 0;
        s->smu_reset_status[0] = s->smu_reset_status[1] = 0;
        s->smu_reset_seen = s->permanent_reset = false;
        memset(s->trigctrl, 0, sizeof(s->trigctrl));
        s->trigctrl[0] = 0x00010402;
        smm_ocds_enable(s, 0, 0);
    }
    s->software_reset = false;
    s->pending_triggers = 0;
    s->application_reset = false;
    s->double_reset_pending = false;
    /*
     * The GPIO callbacks publish physical input levels, not reset-domain
     * state. A source can remain asserted while the reset completes, and a
     * repeated qemu_set_irq() at the same level is not a new rising edge.
     * Clearing these latches unconditionally would turn one held SMU request
     * into a false consecutive reset and permanently stop all CPUs. A cold
     * reset still clears the model; warm resets wait for the source device to
     * deliver a real falling edge.
     */
    if (!warm) {
        s->smu_level = 0;
        s->stm_level = 0;
    }
    s->protinit = 0;
    memset(s->prot, 0, sizeof(s->prot));
    s->prot_cs[0] = s->prot_cs[1] = 0x4c000000;
    memset(s->accen, 0, sizeof(s->accen));
    s->accen[0] = 0x10000003;
    s->accen[2] = UINT32_MAX;
    s->accen[3] = 0xff;
    s->accen[4] = s->accen[5] = 0x00ff00ff;
    s->accen[8] = s->accen[10] = 0x1000;
    s->accen[12] = s->accen[13] = 0x00ff00ff;
}

static void smm_reset_exit(Object *obj, ResetType type)
{
    TC4xSmmState *s = TC4X_SMM(obj);

    for (unsigned i = 0; i < ARRAY_SIZE(s->prot_init); i++) {
        qemu_set_irq(s->prot_init[i], 0);
    }
    /* Keep the warm-domain selector asserted through every device hold phase. */
    qemu_set_irq(TC4X_SMM(obj)->warm_reset, 0);
    qemu_set_irq(TC4X_SMM(obj)->application_reset_out, 0);
    qemu_set_irq(s->debug_retention_out, 0);
    s->debug_retention = false;
    qemu_set_irq(TC4X_SMM(obj)->permanent_reset_out,
                 TC4X_SMM(obj)->permanent_reset);
    smm_update_stm_enables(TC4X_SMM(obj));
}

static const MemoryRegionOps smm_ops = {
    .read_with_attrs = smm_read, .write_with_attrs = smm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void smm_init_done(void *opaque, int n, int level)
{
    TC4xSmmState *s = TC4X_SMM(opaque);
    uint32_t *prot[] = { &s->prot[0], &s->prot[1] };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void smm_init(Object *obj)
{
    TC4xSmmState *s = TC4X_SMM(obj);

    s->reset_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, smm_pending_reset, s);
    memory_region_init_io(&s->mmio, obj, &smm_ops, s, TYPE_TC4X_SMM, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    qdev_init_gpio_in_named(DEVICE(obj), smm_init_done,
                            "init-done", 1);
    qdev_init_gpio_in_named(DEVICE(s), smm_smu_reset, "smu-reset", 4);
    qdev_init_gpio_in_named(DEVICE(s), smm_stm_reset, "stm-reset", 6);
    qdev_init_gpio_in_named(DEVICE(s), smm_ocds_enable, "ocds-enable", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->ocds_enable_out, "ocds-enable-out", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->debug_retention_out,
                             "debug-retention", 1);
    qdev_init_gpio_out_named(DEVICE(s), s->stm_enable, "stm-enable", 6);
    qdev_init_gpio_out_named(DEVICE(s), s->prot_init, "prot-init", 6);
    qdev_init_gpio_out_named(DEVICE(s), &s->peripheral_init_done,
                             "peripheral-init-done", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->warm_reset, "warm-reset", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->application_reset_out,
                             "application-reset", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->permanent_reset_out,
                             "permanent-reset", 1);
    qdev_init_gpio_out_named(DEVICE(s), s->reset_group, "reset-group", 4);
}

static void smm_finalize(Object *obj)
{
    timer_free(TC4X_SMM(obj)->reset_timer);
}

static bool smm_smu_needed(void *opaque)
{
    TC4xSmmState *s = opaque;

    return s->smu_reset_status[0] || s->smu_reset_status[1] ||
           s->pending_triggers || s->smu_level || s->application_reset;
}

static const VMStateDescription vmstate_smm_smu = {
    .name = "tc4x-smm/smu", .version_id = 2, .minimum_version_id = 1,
    .needed = smm_smu_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(smu_reset_status, TC4xSmmState, 2),
        VMSTATE_UINT32(pending_triggers, TC4xSmmState),
        VMSTATE_UINT8(smu_level, TC4xSmmState),
        VMSTATE_BOOL_V(application_reset, TC4xSmmState, 2),
        VMSTATE_END_OF_LIST()
    },
};

static int smm_pre_load(void *opaque)
{
    TC4xSmmState *s = opaque;

    s->smu_reset_status[0] = s->smu_reset_status[1] = 0;
    s->pending_triggers = s->smu_level = 0;
    s->stm_level = 0;
    s->application_reset = false;
    s->smu_reset_seen = s->double_reset_pending = s->permanent_reset = false;
    s->ocds_enabled = s->debug_retention = false;
    s->prot_cs[0] = s->prot_cs[1] = 0x4c000000;
    timer_del(s->reset_timer);
    return 0;
}

static int smm_post_load(void *opaque, int version_id)
{
    TC4xSmmState *s = opaque;

    if ((s->smu_reset_status[0] & ~0xfffffu) ||
        (s->smu_reset_status[1] & ~0xfffffu) ||
        (s->pending_triggers & ~0xfef0u) || s->smu_level > 15 ||
        s->stm_level > 63) {
        return -EINVAL;
    }
    if (s->software_reset) {
        s->pending_triggers |= 1u << 9;
    }
    if (s->application_reset &&
        (!s->pending_triggers || (s->pending_triggers & ~0xfe50u))) {
        return -EINVAL;
    }
    if ((s->double_reset_pending && !(s->pending_triggers & 0x50)) ||
        (s->permanent_reset && (s->pending_triggers || s->software_reset)) ||
        (s->debug_retention && !s->pending_triggers)) {
        return -EINVAL;
    }
    qemu_set_irq(s->warm_reset, !!s->pending_triggers);
    qemu_set_irq(s->application_reset_out, s->application_reset);
    qemu_set_irq(s->permanent_reset_out, s->permanent_reset);
    qemu_set_irq(s->debug_retention_out, s->debug_retention);
    /* OCDS input levels migrate in each connected device. Do not overwrite
     * legacy streams' independent module inputs during device post-load. */
    /* CPU PROT state migrates with the CPU/wrapper. Replaying PINIT_DONE
     * would lock a restored Init state, including defaults from old streams. */
    smm_update_stm_enables(s);
    if (s->pending_triggers) {
        /* Do not reset devices in the middle of restoring the incoming VM. */
        timer_mod(s->reset_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
    }
    return 0;
}

static bool smm_stm_needed(void *opaque)
{
    return TC4X_SMM(opaque)->stm_level != 0;
}

static const VMStateDescription vmstate_smm_stm = {
    .name = "tc4x-smm/stm", .version_id = 1, .minimum_version_id = 1,
    .needed = smm_stm_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(stm_level, TC4xSmmState),
        VMSTATE_END_OF_LIST()
    },
};

static bool smm_double_reset_needed(void *opaque)
{
    TC4xSmmState *s = opaque;

    return s->smu_reset_seen || s->double_reset_pending || s->permanent_reset;
}

static const VMStateDescription vmstate_smm_double_reset = {
    .name = "tc4x-smm/double-reset", .version_id = 1, .minimum_version_id = 1,
    .needed = smm_double_reset_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(smu_reset_seen, TC4xSmmState),
        VMSTATE_BOOL(double_reset_pending, TC4xSmmState),
        VMSTATE_BOOL(permanent_reset, TC4xSmmState),
        VMSTATE_END_OF_LIST()
    },
};

static bool smm_cs_prot_needed(void *opaque)
{
    TC4xSmmState *s = opaque;

    return s->prot_cs[0] != 0x4c000000 || s->prot_cs[1] != 0x4c000000;
}

static const VMStateDescription vmstate_smm_cs_prot = {
    .name = "tc4x-smm/cs-prot", .version_id = 1, .minimum_version_id = 1,
    .needed = smm_cs_prot_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(prot_cs, TC4xSmmState, 2),
        VMSTATE_END_OF_LIST()
    },
};

static bool smm_ocds_needed(void *opaque)
{
    TC4xSmmState *s = opaque;

    return s->ocds_enabled || s->debug_retention;
}

static const VMStateDescription vmstate_smm_ocds = {
    .name = "tc4x-smm/ocds", .version_id = 1, .minimum_version_id = 1,
    .needed = smm_ocds_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(ocds_enabled, TC4xSmmState),
        VMSTATE_BOOL(debug_retention, TC4xSmmState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_smm = {
    .name = TYPE_TC4X_SMM, .version_id = 1, .minimum_version_id = 1,
    .pre_load = smm_pre_load, .post_load = smm_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(prot, TC4xSmmState, 2),
        VMSTATE_UINT32_ARRAY(accen, TC4xSmmState, 16),
        VMSTATE_UINT32_ARRAY(trigctrl, TC4xSmmState, 3),
        VMSTATE_UINT32(usrinfo, TC4xSmmState),
        VMSTATE_UINT32(rststat, TC4xSmmState),
        VMSTATE_UINT32(rststath, TC4xSmmState),
        VMSTATE_UINT32(warmtrig, TC4xSmmState),
        VMSTATE_UINT32(warmtrigh, TC4xSmmState),
        VMSTATE_UINT32(protinit, TC4xSmmState),
        VMSTATE_BOOL(software_reset, TC4xSmmState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_smm_smu, &vmstate_smm_stm, &vmstate_smm_double_reset,
        &vmstate_smm_cs_prot, &vmstate_smm_ocds, NULL
    },
};

static const Property smm_properties[] = {
    DEFINE_PROP_LINK("smu", TC4xSmmState, smu, TYPE_TC4X_SMU, TC4xSmuState *),
};

static void smm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = smm_reset_hold;
    rc->phases.exit = smm_reset_exit;
    dc->vmsd = &vmstate_smm;
    device_class_set_props(dc, smm_properties);
}

static const TypeInfo smm_info = {
    .name = TYPE_TC4X_SMM, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xSmmState), .instance_init = smm_init,
    .instance_finalize = smm_finalize,
    .class_init = smm_class_init,
};

static void smm_register_types(void)
{
    type_register_static(&smm_info);
}
type_init(smm_register_types)
