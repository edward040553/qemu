/*
 * QEMU TriCore Interrupt Router Bus.
 *
 * Copyright (c) 2017 David Brenken <david.brenken@efs-auto.de>
 * Copyright (c) 2026 Parthiban Nallathambi <parthiban@linumiz.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "exec/icount.h"
#include "qemu/main-loop.h"
#include "system/tc4x_irq_window_diag.h"
#include "system/tc4x_timeline.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev.h"
#include "hw/core/registerfields.h"
#include "hw/core/sysbus.h"
#include "hw/intc/tc4x_ir.h"
#include "qemu/bitops.h"
#include "qemu/main-loop.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/typedefs.h"
#include "qapi/error.h"
#include "system/runstate.h"
#include "glib.h"


/* Diagnostic only: observe CP STM hardware pulses cleared inside its ISR. */
static bool stm_ack_trace;
static struct {
    int64_t pulse_ns, ack_ns;
    uint64_t pulses, acks, clear_pending;
} stm_ack_state[3];
static struct {
    unsigned core;
    uint32_t old, written, pc;
    int64_t now, pulse_ns, ack_ns;
} stm_ack_ring[128];
static unsigned stm_ack_seq;
static int stm_ack_core(unsigned src)
{
    return src >= 10 && src <= 42 && ((src - 10) % 16) == 0 ?
           (src - 10) / 16 : -1;
}
static void stm_ack_dump(void)
{
    for (unsigned c = 0; c < 3; c++) {
        fprintf(stderr, "STMACKCOUNT core=%u pulses=%" PRIu64
                " acks=%" PRIu64 " clear_pending=%" PRIu64 "\n",
                c, stm_ack_state[c].pulses, stm_ack_state[c].acks,
                stm_ack_state[c].clear_pending);
    }
    for (unsigned i = 0; i < MIN(stm_ack_seq, 128); i++) {
        unsigned n = stm_ack_seq > 128 ? (stm_ack_seq + i) % 128 : i;
        fprintf(stderr, "STMACKDROP core=%u pc=%08x old=%08x written=%08x"
                " now=%" PRId64 " pulse=%" PRId64 " ack=%" PRId64 "\n",
                stm_ack_ring[n].core, stm_ack_ring[n].pc,
                stm_ack_ring[n].old, stm_ack_ring[n].written,
                stm_ack_ring[n].now, stm_ack_ring[n].pulse_ns,
                stm_ack_ring[n].ack_ns);
    }
}
static void __attribute__((constructor)) stm_ack_init(void)
{
    stm_ack_trace = getenv("TC4X_STM_ACK_TRACE") != NULL;
    if (stm_ack_trace) { atexit(stm_ack_dump); }
}

static void update_active_source(TC4xIRState *s, unsigned src)
{
    uint32_t reg = s->src_regs[src];
    uint32_t sre = s->tc4x_mode ? R_SRC_TC4X_SRE_MASK : R_SRC_TC3X_SRE_MASK;
    uint64_t bit = 1ULL << (src & 63);

    qatomic_set(&s->src_read_snapshot[src], reg);

    if ((reg & R_SRC_SRR_MASK) && (reg & sre)) {
        s->active_sources[src >> 6] |= bit;
    } else {
        s->active_sources[src >> 6] &= ~bit;
    }
}

static void irq_evaluate(void *opaque)
{
    TC4xIRState *pv = opaque;
    uint16_t tos_irq[16];
    uint8_t tos_priority[16] = { 0 };
    uint8_t tos_vm[16] = { 0 };
    uint8_t tos_cs[16] = { 0 };

    for (unsigned i = 0; i < ARRAY_SIZE(tos_irq); i++) {
        tos_irq[i] = 0xFFFF;
    }

    /* Most sources are inactive. Avoid reading thousands of SRC registers
     * for every timer tick, acknowledgement and peripheral request. */
    for (unsigned word = 0; word < DIV_ROUND_UP(pv->num_irqs, 64); word++) {
        uint64_t pending = pv->active_sources[word];

        while (pending) {
            unsigned srcnum = 64 * word + ctz64(pending);
            uint32_t src_reg = pv->src_regs[srcnum];
            uint8_t priority = FIELD_EX32(src_reg, SRC, SRPN);
            uint8_t tos = pv->tc4x_mode ? FIELD_EX32(src_reg, SRC_TC4X, TOS) :
                                          FIELD_EX32(src_reg, SRC_TC3X, TOS);

            pending &= pending - 1;
            if (tos >= ARRAY_SIZE(tos_irq)) {
                continue;
            }

            if ((src_reg & R_SRC_SRR_MASK) &&
                (pv->tc4x_mode ? (src_reg & R_SRC_TC4X_SRE_MASK) :
                                 (src_reg & R_SRC_TC3X_SRE_MASK))) {
                if (qemu_loglevel_mask(CPU_LOG_INT)) {
                    qemu_log("tc4x_ir: pending irq #%d (priority %d, TOS %d)\n",
                             srcnum, priority, tos);
                }
                /* Select the highest-priority pending source for each TOS.  If
                 * priorities tie, retain the lower SRC number for deterministic
                 * behaviour instead of depending on iteration order. */
                if (tos_irq[tos] == 0xFFFF || priority > tos_priority[tos] ||
                    (priority == tos_priority[tos] && srcnum < tos_irq[tos])) {
                    tos_priority[tos] = priority;
                    tos_irq[tos] = srcnum;
                    tos_vm[tos] = FIELD_EX32(src_reg, SRC, VM);
                    tos_cs[tos] = pv->tc4x_mode ?
                        FIELD_EX32(src_reg, SRC_TC4X, CS) : 0;
                }
            }
        }
    }

    uint8_t tos_idx;
    for (tos_idx = 0; tos_idx < pv->num_isps; tos_idx++) {
        uint32_t previous = pv->lwsr[tos_idx];
        uint8_t previous_vm = pv->tos_vm[tos_idx];
        uint8_t previous_cs = pv->tos_cs[tos_idx];

        if (tos_irq[tos_idx] == 0xFFFF) {
            pv->lwsr[tos_idx] = 0;
            pv->tos_cs[tos_idx] = 0;
            pv->tos_vm[tos_idx] = 0;
            if (qemu_loglevel_mask(CPU_LOG_INT)) {
                qemu_log("tc4x_ir: lower TOS %d irq line\n", tos_idx);
            }
            if (!pv->outputs_valid || previous) {
                qemu_irq_lower(pv->isp_irqs[tos_idx]);
            }
        } else {
            pv->tos_cs[tos_idx] = tos_cs[tos_idx];
            pv->tos_vm[tos_idx] = tos_vm[tos_idx];
            pv->lwsr[tos_idx] = FIELD_DP32(0, LWSR, STAT, 1) |
                                FIELD_DP32(0, LWSR, ID, tos_irq[tos_idx]) |
                                FIELD_DP32(0, LWSR, VALID, 1) |
                                FIELD_DP32(0, LWSR, PN, tos_priority[tos_idx]);
            if (pv->tc4x_mode) {
                pv->lwsr[tos_idx] = FIELD_DP32(pv->lwsr[tos_idx], LWSR, CS,
                                               tos_cs[tos_idx]);
            }

            if (qemu_loglevel_mask(CPU_LOG_INT)) {
                qemu_log("tc4x_ir: raise TOS %d irq line (irq: %d, "
                         "priority: %d, vm: %d)\n",
                         tos_idx, tos_irq[tos_idx], tos_priority[tos_idx],
                         pv->tos_vm[tos_idx]);
            }
            /* The consumer reads LWSR when notified. Changes of winner,
             * priority, VM or CS must be delivered even with the pin high. */
            if (!pv->outputs_valid || previous != pv->lwsr[tos_idx] ||
                previous_vm != pv->tos_vm[tos_idx] ||
                previous_cs != pv->tos_cs[tos_idx]) {
                qemu_irq_raise(pv->isp_irqs[tos_idx]);
            }
        }
    }
    pv->outputs_valid = true;
}

void tc4x_ir_cpu_resync(TC4xIRState *s, unsigned tos)
{
    if (tos < s->num_isps) {
        /* A CPU kernel reset leaves the router and its pending sources intact. */
        qemu_set_irq(s->isp_irqs[tos], FIELD_EX32(s->lwsr[tos], LWSR, VALID));
    }
}

static void irq_handler(void *opaque, int srcnum, int level)
{
    TC4xIRState *pv = opaque;

    uint32_t src_reg = pv->src_regs[srcnum];
    bool new_request = level && !(src_reg & R_SRC_SRR_MASK);

    /* Device post_load callbacks restore pins, not new service requests.
     * SRC state is restored separately; counting these highs would set IOV
     * or resurrect an already acknowledged request after migration/loadvm.
     */
    if (runstate_check(RUN_STATE_INMIGRATE) ||
        runstate_check(RUN_STATE_RESTORE_VM)) {
        return;
    }

    if (stm_ack_trace && pv->tc4x_mode && level) {
        int c = stm_ack_core(srcnum);
        if (c >= 0) {
            stm_ack_state[c].pulse_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            stm_ack_state[c].pulses++;
        }
    }
    if (level) {
        if (src_reg & R_SRC_SRR_MASK) {
            src_reg |= R_SRC_IOV_MASK;
            if (qemu_loglevel_mask(CPU_LOG_INT)) {
                qemu_log("tc4x_ir: SRC #%d overflow\n", srcnum);
            }
        }
        src_reg |= R_SRC_SRR_MASK;
    }
    pv->src_regs[srcnum] = src_reg;
    if (pv->tc4x_mode && new_request) {
        tc4x_timeline_record(TC4X_TL_IRQ_REQUEST, srcnum,
            current_cpu ? current_cpu->cpu_index : -1,
            current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
            src_reg, level, 0, 0);
        if (unlikely(tc4x_timeline_mmio_context_enabled)) {
            tc4x_timeline_mmio_note_irq(
                current_cpu ? current_cpu->cpu_index : -1, false);
        }
    }
    update_active_source(pv, srcnum);

    if (qemu_loglevel_mask(CPU_LOG_INT)) {
        qemu_log("tc4x_ir: SRC #%d level %d\n", srcnum, level);
    }
    if (getenv("TC49_DIAG") &&
        ((srcnum >= 716 && srcnum <= 765) || (srcnum >= 2786 &&
                                              srcnum <= 2801))) {
        error_report("tc49-ir: src %d level %d reg=%08x", srcnum, level,
                     pv->src_regs[srcnum]);
    }

    /* SRC requests are latched on high input; the falling half of a pulse
     * changes neither the pending request nor the arbitration result. */
    if (level) {
        irq_evaluate(opaque);
    }
}

/* Clear a raised service request without an acknowledging CPU.  The TC49xN
 * HSM handshake uses general purpose service request registers whose SRR bit
 * is cleared by the HSM firmware once it has picked the request up; a stub
 * that plays the HSM role has to clear it on the CPU's behalf, otherwise the
 * host driver keeps reporting the request as unacknowledged.
 */
void tc4x_ir_src_clear_request(TC4xIRState *s, uint16_t irq)
{
    if (!s || irq >= s->num_irqs) {
        return;
    }

    if (s->src_regs[irq] & R_SRC_SRR_MASK) {
        s->src_regs[irq] &= ~R_SRC_SRR_MASK;
        update_active_source(s, irq);
        irq_evaluate(s);
    }
}

void tc4x_ir_irq_acknowledge(TC4xIRState *s, uint16_t irq, uint8_t tos)
{
    uint32_t src_reg;

    if (!s || irq >= s->num_irqs || tos >= s->num_isps) {
        return;
    }

    if (s->tc4x_mode) {
        tc4x_irq_window_begin(irq);
        if (tc4x_timeline_irq_accept_enabled()) {
            tc4x_timeline_record(TC4X_TL_IRQ_ACCEPT, irq,
                current_cpu ? current_cpu->cpu_index : -1,
                current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
                s->src_regs[irq], tos, s->lwsr[tos], 0);
            if (unlikely(tc4x_timeline_mmio_context_enabled)) {
                tc4x_timeline_mmio_note_irq(
                    current_cpu ? current_cpu->cpu_index : -1, true);
            }
        }
    }

    /* Capture LWSR into LASR before clearing */
    s->lasr = FIELD_DP32(0, LASR, ENTER, 1) |
              FIELD_DP32(0, LASR, ID, irq) |
              FIELD_DP32(0, LASR, PN, FIELD_EX32(s->lwsr[tos], LWSR, PN)) |
              FIELD_DP32(0, LASR, VM, s->tos_vm[tos]) |
              FIELD_DP32(0, LASR, CS, s->tos_cs[tos]);
    s->lasr_cpu[tos] = s->lasr;

    if (stm_ack_trace && s->tc4x_mode) {
        int c = stm_ack_core(irq);
        if (c >= 0) {
            stm_ack_state[c].ack_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            stm_ack_state[c].acks++;
        }
    }
    src_reg = s->src_regs[irq];
    src_reg &= ~R_SRC_SRR_MASK;
    s->src_regs[irq] = src_reg;
    update_active_source(s, irq);

    irq_evaluate(s);
}

static uint64_t tc4x_ir_src_regs_read(void *opaque, hwaddr offset,
                                         unsigned size)
{
    TC4xIRState *s = (TC4xIRState *)opaque;
    hwaddr srcnum = offset >> 2;

    if (s->tc27x_mode) {
        static const uint16_t tc27x_src_map[] = {
            [0x080 / 4] = 9, [0x084 / 4] = 10, [0x088 / 4] = 11,
            [0x490 / 4] = 103,
        };
        if (srcnum < ARRAY_SIZE(tc27x_src_map) && tc27x_src_map[srcnum]) {
            srcnum = tc27x_src_map[srcnum];
        }
    }

    if (srcnum < s->num_irqs) {
        uint32_t value = s->src_lockless ?
                         qatomic_read(&s->src_read_snapshot[srcnum]) :
                         s->src_regs[srcnum];
        return value >> (8 * (offset & 3));
    }

    return 0;
}

static void tc4x_ir_src_regs_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size)
{
    TC4xIRState *s = (TC4xIRState *)opaque;
    hwaddr srcnum = offset >> 2;
    BQL_LOCK_GUARD();

    if (s->tc27x_mode) {
        static const uint16_t tc27x_src_map[] = {
            [0x080 / 4] = 9, [0x084 / 4] = 10, [0x088 / 4] = 11,
            [0x490 / 4] = 103,
        };
        if (srcnum < ARRAY_SIZE(tc27x_src_map) && tc27x_src_map[srcnum]) {
            srcnum = tc27x_src_map[srcnum];
        }
    }

    if (srcnum >= s->num_irqs) {
        if (qemu_loglevel_mask(CPU_LOG_INT)) {
            qemu_log(
                "tc4x_ir: write to unmapped SRC offset 0x" HWADDR_FMT_plx
                "\n",
                offset);
        }
        return;
    }

    uint32_t old_src = s->src_regs[srcnum];
    unsigned shift = 8 * (offset & 3);
    uint32_t lane_mask = MAKE_64BIT_MASK(shift, size * 8);
    uint32_t written = (uint32_t)value << shift;
    uint32_t merged = (s->src_regs[srcnum] & ~lane_mask) |
                      (written & lane_mask);
    uint32_t srcc = merged & ~(R_SRC_SETR_MASK | R_SRC_CLRR_MASK | R_SRC_SRR_MASK |
                              R_SRC_IOV_MASK | R_SRC_IOVCLR_MASK);
    bool setr = written & R_SRC_SETR_MASK;
    bool clrr = written & R_SRC_CLRR_MASK;
    bool sws = !s->tc4x_mode && (written & R_SRC_TC3X_SWS_MASK);
    bool swsclr = !s->tc4x_mode && (written & R_SRC_TC3X_SWSCLR_MASK);
    bool iovclr = written & R_SRC_IOVCLR_MASK;

    if (s->tc4x_mode) {
        srcc &= R_SRC_SRPN_MASK | R_SRC_VM_MASK | R_SRC_TC4X_CS_MASK |
                R_SRC_TC4X_TOS_MASK | R_SRC_TC4X_SRE_MASK;
    }

    if (stm_ack_trace && s->tc4x_mode && clrr &&
        (s->src_regs[srcnum] & R_SRC_SRR_MASK)) {
        int c = stm_ack_core(srcnum);
        if (c >= 0) {
            unsigned n = stm_ack_seq++ % ARRAY_SIZE(stm_ack_ring);
            stm_ack_state[c].clear_pending++;
            stm_ack_ring[n].core = c;
            stm_ack_ring[n].old = s->src_regs[srcnum];
            stm_ack_ring[n].written = written;
            stm_ack_ring[n].now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            stm_ack_ring[n].pulse_ns = stm_ack_state[c].pulse_ns;
            stm_ack_ring[n].ack_ns = stm_ack_state[c].ack_ns;
            stm_ack_ring[n].pc = current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0;
        }
    }
    if (s->tc4x_mode && clrr) {
        tc4x_timeline_record(TC4X_TL_IRQ_CLEAR, srcnum,
            current_cpu ? current_cpu->cpu_index : -1,
            current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
            old_src, value,
            !!(old_src & R_SRC_SRR_MASK), 0);
        tc4x_irq_window_end(srcnum, !!(s->src_regs[srcnum] & R_SRC_SRR_MASK));
    }
    if ((setr || sws) && !(clrr || swsclr)) {
        srcc |= R_SRC_SRR_MASK;
    } else if (clrr || swsclr) {
        srcc &= ~R_SRC_SRR_MASK;
    } else {
        srcc |= s->src_regs[srcnum] & R_SRC_SRR_MASK;
    }

    if (!iovclr) {
        srcc |= s->src_regs[srcnum] & R_SRC_IOV_MASK;
    }

    s->src_regs[srcnum] = srcc;
    if (s->tc4x_mode && !(old_src & R_SRC_SRR_MASK) &&
        (srcc & R_SRC_SRR_MASK)) {
        tc4x_timeline_record(TC4X_TL_IRQ_REQUEST, srcnum,
            current_cpu ? current_cpu->cpu_index : -1,
            current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0,
            srcc, value, 0, 0);
    }
    update_active_source(s, srcnum);
    if (getenv("TC49_DIAG") &&
        ((srcnum >= 716 && srcnum <= 765) || (srcnum >= 2786 &&
                                              srcnum <= 2801))) {
        error_report("tc49-ir: wr src %u val=%08x -> %08x", (unsigned)srcnum,
                     (uint32_t)value, srcc);
    }

    if (qemu_loglevel_mask(CPU_LOG_INT)) {
        qemu_log("tc4x_ir: SRC %lu now %s (SRPN %d)\n", srcnum,
                 (srcc &
                  (s->tc4x_mode ? R_SRC_TC4X_SRE_MASK : R_SRC_TC3X_SRE_MASK)) ?
                     "enabled" :
                     "disabled",
                 FIELD_EX32(srcc, SRC, SRPN));
    }

    irq_evaluate(opaque);
}


/* Reads have no side effects. The atomic snapshot is published by each
 * locked state writer, including acknowledge, INT.IOVCLR, reset and load. */
static MemTxResult tc4x_ir_src_read_attrs(void *opaque, hwaddr offset,
                                             uint64_t *value, unsigned size,
                                             MemTxAttrs attrs)
{
    TC4xIRState *s = opaque;

    if (s->src_lockless) {
        *value = tc4x_ir_src_regs_read(s, offset, size);
        if (getenv("TC3XX_SRC_TRACE")) {
            uint32_t pc = current_cpu ?
                          ((CPUTriCoreState *)cpu_env(current_cpu))->PC : 0;
            qemu_log("SRC rd off=%03x pc=%08x val=%08x\n",
                     (unsigned)offset, pc, (uint32_t)*value);
        }
        return MEMTX_OK;
    }
    BQL_LOCK_GUARD();
    *value = tc4x_ir_src_regs_read(s, offset, size);
    if (getenv("TC3XX_SRC_TRACE")) {
        uint32_t pc = current_cpu ?
                      ((CPUTriCoreState *)cpu_env(current_cpu))->PC : 0;
        qemu_log("SRC rd off=%03x pc=%08x val=%08x\n",
                 (unsigned)offset, pc, (uint32_t)*value);
    }
    return MEMTX_OK;
}

static MemTxResult tc4x_ir_src_write_attrs(void *opaque, hwaddr offset,
                                              uint64_t value, unsigned size,
                                              MemTxAttrs attrs)
{
    TC4xIRState *s = opaque;
    unsigned src = offset >> 2;

    if (getenv("TC3XX_SRC_TRACE")) {
        uint32_t pc = current_cpu ?
                      ((CPUTriCoreState *)cpu_env(current_cpu))->PC : 0;
        qemu_log("SRC wr off=%03x pc=%08x val=%08x\n",
                 (unsigned)offset, pc, (uint32_t)value);
    }

    if (s->src_noop_write && !bql_locked() && !attrs.unspecified &&
        !attrs.debug && size == 4 && !(offset & 3) && src < s->num_irqs &&
        !qemu_loglevel_mask(CPU_LOG_INT)) {
        uint32_t old = qatomic_read(&s->src_read_snapshot[src]);
        uint32_t written = value;
        uint32_t next = written & (R_SRC_SRPN_MASK | R_SRC_VM_MASK |
            R_SRC_TC4X_CS_MASK | R_SRC_TC4X_TOS_MASK | R_SRC_TC4X_SRE_MASK);

        if (!(written & R_SRC_CLRR_MASK)) {
            next |= written & R_SRC_SETR_MASK ? R_SRC_SRR_MASK :
                    old & R_SRC_SRR_MASK;
        }
        if (!(written & R_SRC_IOVCLR_MASK)) {
            next |= old & R_SRC_IOV_MASK;
        }
        /* Linearize a no-change write at the atomic read. A concurrent
         * request may arrive afterwards; it must remain pending. Anything
         * that changes SRR, IOV, routing or priority uses the original path.
         * In particular, CLRR of a pending request is never bypassed. */
        if (next == old) {
            /* Optional observer follows the same no-change linearization
             * point. It only closes this vCPU's private diagnostic record. */
            if (s->src_noop_observe && (written & R_SRC_CLRR_MASK)) {
                tc4x_irq_window_end(src, false);
            }
            if ((written & R_SRC_CLRR_MASK) && current_cpu) {
                tricore_diagnostic_irq_request_end(cpu_env(current_cpu), src);
            }
            return MEMTX_OK;
        }
    }
    BQL_LOCK_GUARD();
    tc4x_ir_src_regs_write(s, offset, value, size);
    if (s->tc4x_mode && current_cpu &&
        (((uint32_t)value << (8 * (offset & 3))) & R_SRC_CLRR_MASK)) {
        tricore_diagnostic_irq_request_end(cpu_env(current_cpu), src);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps tc4x_ir_src_regs_ops = {
        .read_with_attrs = tc4x_ir_src_read_attrs,
        .write_with_attrs = tc4x_ir_src_write_attrs,
        .valid = {.min_access_size = 1, .max_access_size = 4, },
        .endianness = DEVICE_LITTLE_ENDIAN, };

/*
 * IR INT registers (LWSR, LASR, VMEN etc.)
 * LWSR offset: 0x0C00 + z*0x34 + y*4 (z=ICU, y=VM)
 * z selects the core; y selects the VM within that core.
 */
#define IR_INT_LWSR_BASE 0x0C00
#define IR_INT_ICU_STRIDE 0x34
#define IR_INT_LASR_OFF 0x20
#define IR_INT_VMEN_OFF 0x30
#define IR_INT_ID_OFF 0x08

/* Module ID: IR module number 0x00B9, type 0xC0, rev 0x13 */
#define IR_INT_MOD_ID 0x00B9C013

/*
 * TC49 HSM host notification path (IfxInt/IfxSrc TC49xN register tables).
 * These are command/status views of SRC_GPSR6SR0/1, not SRC aliases:
 * SETR/SRR/IOV/IOVCLR use bits 29/28/30/31. DATA, locking and broadcast
 * operations are not implemented by this minimal doorbell path.
 */
static int tc4x_ir_hsm_doorbell(TC4xIRState *s, hwaddr offset)
{
    return s->tc49_hsm_doorbells &&
           (offset == 0x8a0 || offset == 0x8a4) ?
           1336 + (offset - 0x8a0) / 4 : -1;
}

static uint64_t tc4x_ir_intregs_read(void *opaque, hwaddr offset,
                                        unsigned size)
{
    TC4xIRState *s = (TC4xIRState *)opaque;
    int src = tc4x_ir_hsm_doorbell(s, offset);

    if (src >= 0 && src < s->num_irqs) {
        return ((s->src_regs[src] & R_SRC_SRR_MASK) ? 1u << 28 : 0) |
               ((s->src_regs[src] & R_SRC_IOV_MASK) ? 1u << 30 : 0);
    }

    if (offset == IR_INT_ID_OFF) {
        return IR_INT_MOD_ID;
    }

    if (s->tc4x_mode) {
        /* TC4x LWSR: 0x0C00 + z*0x34 + y*4 */
        if (offset >= IR_INT_LWSR_BASE) {
            unsigned core = (offset - IR_INT_LWSR_BASE) / IR_INT_ICU_STRIDE;
            unsigned reg = (offset - IR_INT_LWSR_BASE) % IR_INT_ICU_STRIDE;
            if (core >= s->num_isps) {
                return 0;
            }
            if (reg < IR_INT_LASR_OFF) {
                return reg / 4 == s->tos_vm[core] ? s->lwsr[core] : 0;
            }
            if (reg == IR_INT_LASR_OFF) {
                return s->lasr_cpu[core];
            }
            if (reg == IR_INT_VMEN_OFF) {
                return 0xFF;
            }
        }
    } else {
        /* TC3x LWSR: 0x200 + x*0x10 */
        if (offset >= 0x200 && offset < 0x200 + 0x10 * 8) {
            uint32_t x = (offset - 0x200) / 0x10;
            uint32_t sub = (offset - 0x200) % 0x10;
            if (sub == 0 && x < 8) {
                return s->lwsr[x];
            }
            if (sub == 4 && x < 8) {
                return s->lasr;
            }
        }
    }

    return 0;
}

static void tc4x_ir_intregs_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    TC4xIRState *s = opaque;
    int src = tc4x_ir_hsm_doorbell(s, offset);

    if (src >= 0 && src < s->num_irqs) {
        if (value & (1u << 31)) {
            s->src_regs[src] &= ~R_SRC_IOV_MASK;
            qatomic_set(&s->src_read_snapshot[src], s->src_regs[src]);
        }
        if (value & (1u << 29)) {
            irq_handler(s, src, 1);
        }
    }
    /* LWSR/LASR are read-only from software side */
}

static const MemoryRegionOps tc4x_ir_intregs_ops = {
        .read = tc4x_ir_intregs_read,
        .write = tc4x_ir_intregs_write,
        .valid = {.min_access_size = 4, .max_access_size = 4, },
        .endianness = DEVICE_LITTLE_ENDIAN, };


static void tc4x_ir_init(Object *obj)
{
    TC4xIRState *pv = TC4X_IR(obj);

    memory_region_init_io(&pv->src_region, OBJECT(pv), &tc4x_ir_src_regs_ops,
                          pv, "tc4x_ir.src", 0x4000);
    memory_region_init_io(&pv->int_region, OBJECT(pv), &tc4x_ir_intregs_ops,
                          pv, "tc4x_ir.int", 0x1000);
}

static void tc4x_ir_realize(DeviceState *dev, Error **errp)
{
    struct TC4xIRState *pv = TC4X_IR(dev);

    if (pv->num_isps == 0 || pv->num_isps > ARRAY_SIZE(pv->lwsr)) {
        error_setg(errp, "tc4x_ir: num-isps must be between 1 and %zu",
                   ARRAY_SIZE(pv->lwsr));
        return;
    }
    if (pv->num_cpu_isps > pv->num_isps) {
        error_setg(errp, "tc4x_ir: num-cpu-isps cannot exceed num-isps");
        return;
    }
    if (pv->num_irqs == 0 || pv->num_irqs > 0x1000) {
        error_setg(errp, "tc4x_ir: num-irqs must be between 1 and 4096");
        return;
    }

    pv->src_regs = g_malloc0_n(pv->num_irqs, sizeof(uint32_t));
    pv->src_lockless = pv->tc4x_mode && !icount_enabled() &&
        pv->num_irqs <= ARRAY_SIZE(pv->src_read_snapshot) &&
        getenv("TC4X_IR_FASTREAD");
    pv->src_noop_observe = getenv("TC4X_IRQ_WINDOW") &&
                           getenv("TC4X_IRQ_WINDOW_KEEP_FAST");
    pv->src_noop_write = pv->src_lockless && getenv("TC4X_IR_FASTNOOP") &&
        !getenv("TC4X_STM_ACK_TRACE") &&
        (!getenv("TC4X_IRQ_WINDOW") || pv->src_noop_observe) &&
        !getenv("TC49_DIAG");
    if (pv->src_lockless) {
        memory_region_enable_lockless_io(&pv->src_region);
        pv->src_region.disable_reentrancy_guard = true;
    }

    pv->isp_irqs = g_malloc_n(pv->num_isps, sizeof(qemu_irq));
    qdev_init_gpio_in_named(DEVICE(pv), irq_handler, "irq", pv->num_irqs);
    qdev_init_gpio_out_named(DEVICE(pv), pv->isp_irqs, "isp", pv->num_isps);

    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &pv->int_region);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &pv->src_region);
}

static const Property tc4x_ir_properties[] = {
    DEFINE_PROP_BOOL("tc4x-mode", TC4xIRState, tc4x_mode, false),
    DEFINE_PROP_BOOL("tc49-hsm-doorbells", TC4xIRState,
                     tc49_hsm_doorbells, false),
    DEFINE_PROP_BOOL("tc27x-mode", TC4xIRState, tc27x_mode, false),
    DEFINE_PROP_UINT8("num-cpu-isps", TC4xIRState, num_cpu_isps, 0),
    DEFINE_PROP_UINT8("num-isps", TC4xIRState, num_isps, 1),
    DEFINE_PROP_UINT16("num-irqs", TC4xIRState, num_irqs, 256),
};

static int tc4x_ir_post_load(void *opaque, int version_id)
{
    TC4xIRState *s = opaque;

    memset(s->active_sources, 0, sizeof(s->active_sources));
    s->outputs_valid = false;
    for (unsigned src = 0; src < s->num_irqs; src++) {
        update_active_source(s, src);
    }
    if (version_id >= 3) {
        irq_evaluate(s);
    }
    return 0;
}

static const VMStateDescription vmstate_tc4x_ir = {
    .name = "tc4x-ir",
    .version_id = 3,
    .minimum_version_id = 1,
    .post_load = tc4x_ir_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(lwsr, TC4xIRState, 16),
        VMSTATE_UINT32(lasr, TC4xIRState),
        VMSTATE_UINT8_ARRAY(tos_cs, TC4xIRState, 16),
        VMSTATE_UINT8(num_cpu_isps, TC4xIRState),
        VMSTATE_UINT32_ARRAY_V(lasr_cpu, TC4xIRState, 16, 2),
        VMSTATE_UINT8_ARRAY_V(tos_vm, TC4xIRState, 16, 2),
        VMSTATE_UINT16_EQUAL_V(num_irqs, TC4xIRState, 3),
        {
            .name = "src_regs",
            .version_id = 3,
            .num_indirect = vmstate_field_offset(TC4xIRState, num_irqs),
            .info = &vmstate_info_uint32,
            .size = sizeof(uint32_t),
            .flags = VMS_VARRAY | VMS_POINTER,
            .offset = vmstate_offset_pointer(TC4xIRState, src_regs, uint32_t),
        },
        VMSTATE_END_OF_LIST()
    }
};

static void tc4x_ir_reset(DeviceState *dev)
{
    TC4xIRState *s = TC4X_IR(dev);

    memset(s->src_regs, 0, s->num_irqs * sizeof(*s->src_regs));
    for (unsigned src = 0; src < s->num_irqs; src++) {
        qatomic_set(&s->src_read_snapshot[src], 0);
    }

    memset(s->lwsr, 0, sizeof(s->lwsr));
    memset(s->lasr_cpu, 0, sizeof(s->lasr_cpu));
    memset(s->tos_cs, 0, sizeof(s->tos_cs));
    memset(s->tos_vm, 0, sizeof(s->tos_vm));
    s->lasr = 0;
    memset(s->active_sources, 0, sizeof(s->active_sources));
    s->outputs_valid = false;
    irq_evaluate(s);
}

static void tc4x_ir_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->user_creatable = false;
    dc->realize = tc4x_ir_realize;
    device_class_set_legacy_reset(dc, tc4x_ir_reset);
    dc->vmsd = &vmstate_tc4x_ir;
    device_class_set_props(dc, tc4x_ir_properties);
}

static TypeInfo tc4x_ir_info = {
    .name = "tc4x_ir",
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xIRState),
    .instance_init = tc4x_ir_init,
    .class_init = tc4x_ir_class_init,
};

static void tc4x_ir_register(void)
{
    type_register_static(&tc4x_ir_info);
}

type_init(tc4x_ir_register)
