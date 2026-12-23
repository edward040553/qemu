/*
 * TC4Z DMA0/1, following the TC4ZxA IfxDma SFR and iLLD contracts.
 * Clocked normal transfers, channel/RP configuration and software requests.
 * Normal/accumulated/checked linked lists and IEEE 802.3 data/address CRCs.
 * IR hardware requests, including channel selection and CS group filtering.
 * Pattern detection supports single-move 8/16/32-bit transfers.
 * Double buffering supports software and automatic hardware buffer switching.
 * Conditional lists support single-move byte transfers. Bus protection is
 * incomplete.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/lockable.h"
#include "cpu.h"
#include "hw/tricore/tc4x_dma.h"
#include "hw/tricore/tc4x_peripheral_time.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "system/address-spaces.h"
#include "exec/icount.h"
#include <zlib.h>

#define REG(s, off) ((s)->regs[(off) / 4])
#define CH(s, c, off) REG(s, 0x2000 + (c) * 0x20 + (off))
#define RP(s, p, off) REG(s, 0x1000 + (p) * 0x80 + (off))
#define HRR(s, c) REG(s, 0x1800 + (c) * 4)
#define TSR(s, c) REG(s, 0x1e00 + (c) * 4)
#define ICH (1U << 18)
#define BUFFER (1U << 22)
#define FROZEN (1U << 23)
#define DMA_ID 0x0087c005U /* UM 9.4.5: module 0x87, type 0xc0, revision 5. */
#define DMA_ME_IDLE UINT16_MAX
#define ME_SR(s, m) REG(s, 0x410 + (m) * 0x200)
#define ME_TCS(s, m, off) REG(s, 0x460 + (m) * 0x200 + (off))


void tc4x_dma_diag_spi(const char *, uint32_t, uint32_t, uint32_t,
                       uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                       int64_t, int64_t, uint64_t, unsigned);
void tc4x_dma_diag_dump(void);

/* Analysis-only bounded history; never copied to the maintained tree. */
typedef struct DmaDiagEntry {
    const char *kind;
    int64_t ns, due[3], origin;
    uint64_t hz;
    unsigned channel, synchronizing;
    int cpu;
    uint32_t pc, sp, off, value, r[10];
} DmaDiagEntry;
static DmaDiagEntry dma_diag_entries[8192];
static unsigned dma_diag_count;
static DmaDiagEntry *dma_diag_new(const char *kind, uint32_t off, uint32_t v)
{
    DmaDiagEntry *e;
    static int enabled = -1;
    if (enabled < 0) {
        enabled = getenv("TC4X_DMA_RING") != NULL;
        if (enabled) { atexit(tc4x_dma_diag_dump); }
    }
    if (!enabled) { return NULL; }
    e = &dma_diag_entries[dma_diag_count++ % 8192];
    memset(e, 0, sizeof(*e));
    e->kind = kind;
    e->ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    e->cpu = current_cpu ? current_cpu->cpu_index : -1;
    if (current_cpu) {
        CPUTriCoreState *env = cpu_env(current_cpu);
        e->pc = env->PC;
        e->sp = env->gpr_a[10];
    }
    e->off = off;
    e->value = v;
    return e;
}
static void dma_diag_record(TC4xDmaState *s, unsigned c,
                            const char *kind, uint32_t off, uint32_t v)
{
    DmaDiagEntry *e;
    if (c >= s->channels ||
        (c != 22 && (CH(s, c, 8) & ~0x1ffU) != 0xf4401e00 &&
         (CH(s, c, 12) & ~0x1ffU) != 0xf4401e00) ||
        !(e = dma_diag_new(kind, off, v))) { return; }
    e->channel = c;
    e->due[0] = s->me_deadline[0]; e->due[1] = s->me_deadline[1];
    e->due[2] = s->control_deadline; e->origin = s->sync_time;
    e->synchronizing = s->syncing;
    e->hz = clock_get_hz(s->fclock);
    for (unsigned i = 0; i < 8; i++) { e->r[i] = CH(s, c, i * 4); }
    e->r[8] = TSR(s, c);
    e->r[9] = s->pending[c] | ((s->me_channel[0] == c) << 1) |
              ((s->me_channel[1] == c) << 2);
}
void tc4x_dma_diag_spi(const char *kind, uint32_t off, uint32_t v,
                       uint32_t global, uint32_t config, uint32_t status,
                       uint32_t bacon, uint32_t word, uint32_t busy,
                       int64_t due, int64_t origin, uint64_t hz, unsigned syncing)
{
    DmaDiagEntry *e = dma_diag_new(kind, off, v);
    if (!e) { return; }
    e->r[0] = global; e->r[1] = config; e->r[2] = status;
    e->r[3] = bacon; e->r[4] = word; e->r[5] = busy;
    e->due[0] = due; e->origin = origin; e->hz = hz;
    e->synchronizing = syncing;
}
void tc4x_dma_diag_dump(void)
{
    unsigned n = dma_diag_count;
    for (unsigned i = n > 8192 ? n - 8192 : 0; i < n; i++) {
        DmaDiagEntry *e = &dma_diag_entries[i % 8192];
        fprintf(stderr, "DMARING %u %s t=%" PRId64 " cpu=%d pc=%08x sp=%08x off=%08x value=%08x",
                i, e->kind, e->ns, e->cpu, e->pc, e->sp, e->off, e->value);
        for (unsigned j = 0; j < 10; j++) { fprintf(stderr, " %08x", e->r[j]); }
        fprintf(stderr, "\n");
        fprintf(stderr, "DMATIME %u ch=%u due=%" PRId64 ",%" PRId64 ",%" PRId64
                " origin=%" PRId64 " hz=%" PRIu64 " syncing=%u\n",
                i, e->channel, e->due[0], e->due[1], e->due[2],
                e->origin, e->hz, e->synchronizing);
    }
}

/* Isolated idle DMA I/O: BQL -> local mutex on every slow/mutating entry.
 * Fast entries take only the local mutex, never call another device, and
 * release it before attempting BQL. The ready bit is derived under BQL at
 * outermost exit, not from concurrent reads of Clock or timer internals. */
static bool dma_local_io, dma_local_verify;
static uint64_t dma_local_reads[8], dma_local_writes[8];
static uint64_t dma_local_fallback[8], dma_local_verified[8];
static void dma_local_refresh(TC4xDmaState *s);

static void dma_local_dump(void)
{
    for (unsigned c = 0; c < 8; c++) {
        fprintf(stderr, "DMALOCAL cpu=%u reads=%"PRIu64" writes=%"PRIu64
                " fallback=%"PRIu64" verified=%"PRIu64"\n", c,
                dma_local_reads[c], dma_local_writes[c],
                dma_local_fallback[c], dma_local_verified[c]);
    }
}

static void __attribute__((constructor)) dma_local_init_flags(void)
{
    /* The existing DMA ring expects every access under BQL. */
    dma_local_io = getenv("TC4X_DMA_LOCAL_IO") != NULL &&
                   getenv("TC4X_DMA_RING") == NULL;
    dma_local_verify = getenv("TC4X_DMA_LOCAL_VERIFY") != NULL;
    if (dma_local_io) {
        atexit(dma_local_dump);
    }
}

typedef struct DmaLocalGuard {
    TC4xDmaState *s;
} DmaLocalGuard;

static DmaLocalGuard dma_local_begin(TC4xDmaState *s)
{
    if (!dma_local_io) {
        return (DmaLocalGuard) { 0 };
    }
    assert(bql_locked());
    qemu_rec_mutex_lock(&s->local_mutex);
    s->local_depth++;
    return (DmaLocalGuard) { s };
}

static void dma_local_end(DmaLocalGuard *guard)
{
    TC4xDmaState *s = guard->s;
    if (s) {
        assert(bql_locked() && s->local_depth);
        if (!--s->local_depth) {
            dma_local_refresh(s);
        }
        qemu_rec_mutex_unlock(&s->local_mutex);
    }
}
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(DmaLocalGuard, dma_local_end)
#define DMA_LOCAL_GUARD(s) g_auto(DmaLocalGuard) local_guard = dma_local_begin(s)


static void dma_sync(TC4xDmaState *s);
static void dma_step(TC4xDmaState *s, int64_t now);
static int64_t dma_short_coalesce_ns;
static bool dma_coalescing;

static void __attribute__((constructor)) dma_coalesce_init(void)
{
    const char *setting = getenv("TC4X_DMA_SHORT_NS");

    if (setting) {
        dma_short_coalesce_ns =
            MIN(1000000, MAX(0, g_ascii_strtoll(setting, NULL, 0)));
    }
}

static int64_t dma_phase_now(TC4xDmaState *s)
{
    return s->syncing ? s->sync_time : tc4x_peripheral_time_ns();
}

static bool dma_double_buffered(uint32_t adicr)
{
    unsigned shadow = (adicr >> 16) & 15;

    return shadow >= 8 && shadow <= 11;
}

static unsigned dma_address_register(TC4xDmaState *s, unsigned c, bool dest)
{
    uint32_t adicr = CH(s, c, 0x10);

    if (dma_double_buffered(adicr) && (CH(s, c, 0x1c) & BUFFER) &&
        !!(adicr & (1U << 17)) == dest) {
        return 0x18;
    }
    return dest ? 0xc : 8;
}

/* UM 9.4.13-21: active ME registers are read-only OCDS views. They
 * retain the last loaded TCS until the ME loads another channel or resets.
 * Transfer execution is atomic in this functional model; RS/WS cover the
 * synchronous bus access, not the scheduled transfer delay. */
static void dma_me_capture(TC4xDmaState *s, unsigned me, unsigned c)
{
    ME_SR(s, me) = (c << 16) | (ME_SR(s, me) & 0x11);
    for (unsigned i = 0; i < 8; i++) {
        ME_TCS(s, me, i * 4) = CH(s, c, i * 4);
    }
    ME_TCS(s, me, 8) = CH(s, c, dma_address_register(s, c, false));
    ME_TCS(s, me, 12) = CH(s, c, dma_address_register(s, c, true));
    ME_TCS(s, me, 0x10) &= 0xff7fffff;
    ME_TCS(s, me, 0x14) &= 0x1fff3fff;
    ME_TCS(s, me, 0x1c) &= 0x00cfbfff;
}

static bool dma_me_register(hwaddr off)
{
    unsigned sub = off & 0x1ff;

    return off >= 0x400 && off < 0x800 &&
           (sub == 0x10 || (sub >= 0x60 && sub < 0x80));
}

static void dma_me_ocds_input(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4X_DMA(opaque)->me_ocds_enabled = !!level;
}

static void dma_switch_buffer(TC4xDmaState *s, unsigned c)
{
    uint32_t *csr = &CH(s, c, 0x1c);

    *csr = ((*csr ^ BUFFER) & ~0x3fffU) | FROZEN |
           MAX(1, CH(s, c, 0x14) & 0x3fff);
    s->switch_pending[c] = false;
    s->buffer_full[c] = false;
    s->pending[c] = false;
    TSR(s, c) &= ~8U;
}

static void dma_time_sync(TC4xDmaState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t elapsed = MAX(now - s->time_epoch, 0);
    uint64_t period = clock_get(s->fstm);
    uint64_t lo = elapsed << 32, hi = elapsed >> 32;

    s->time_epoch = now;
    if (period && !(REG(s, 0x8c) & (1U << 29))) {
        lo += s->time_fraction;
        hi += lo < s->time_fraction;
        s->time_fraction = divu128(&lo, &hi, period);
        REG(s, 0x80) += lo;
    }
}

static void dma_time_suspend_update(TC4xDmaState *s)
{
    bool suspended = s->time_ocds_enabled && s->time_suspend_request &&
                     ((REG(s, 0x8c) >> 24) & 15) == 2;

    REG(s, 0x8c) = (REG(s, 0x8c) & ~(1U << 29)) |
                   (suspended ? 1U << 29 : 0);
}

static void dma_time_ocds_input(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    dma_time_sync(s);
    s->time_ocds_enabled = !!level;
    dma_time_suspend_update(s);
}

static void dma_time_suspend_input(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    dma_time_sync(s);
    s->time_suspend_request = !!level;
    dma_time_suspend_update(s);
}

/* Isolated default-off scans of existing state; no new cached or migrated state. */
static bool dma_sparse_maintenance, dma_sparse_verify;
static uint64_t dma_sparse_control_checks, dma_sparse_irq_skipped;
static uint64_t dma_sparse_suspend_fast;

static void dma_sparse_dump(void)
{
    fprintf(stderr, "DMASPARSE control_checks=%"PRIu64
            " irq_skipped=%"PRIu64" suspend_fast=%"PRIu64"\n",
            dma_sparse_control_checks, dma_sparse_irq_skipped,
            dma_sparse_suspend_fast);
}
static void __attribute__((constructor)) dma_sparse_init(void)
{
    dma_sparse_maintenance = getenv("TC4X_DMA_SPARSE_MAINTENANCE") != NULL;
    dma_sparse_verify = getenv("TC4X_DMA_SPARSE_VERIFY") != NULL;
    if (dma_sparse_verify) {
        atexit(dma_sparse_dump);
    }
}

static void dma_update_irqs(TC4xDmaState *s)
{
    /* Requests are event pulses. Status flags are retained for polling only. */
    QEMU_BUILD_BUG_ON(sizeof(s->irq_level[0]) != 1);
    for (unsigned i = 0; i < 145; i++) {
        if (dma_sparse_maintenance && i + 8 <= 145) {
            uint64_t occupied;
            memcpy(&occupied, &s->irq_level[i], sizeof(occupied));
            if (!occupied) {
                if (dma_sparse_verify) {
                    for (unsigned j = i; j < i + 8; j++) {
                        assert(!s->irq_level[j]);
                    }
                    dma_sparse_irq_skipped += 8;
                }
                i += 7;
                continue;
            }
        }
        if (s->irq_level[i]) {
            s->irq_level[i] = false;
            qemu_irq_lower(s->irq[i]);
        }
    }
}

static bool dma_channel_active(TC4xDmaState *s, unsigned c)
{
    return s->me_channel[0] == c || s->me_channel[1] == c;
}

/* UM 9.5.1: a suspend request blocks dispatch before acknowledgement;
 * the current transfer must still write its TCS back at the boundary. */
static bool dma_channel_suspend_requested(TC4xDmaState *s, unsigned c)
{
    return s->channel_suspend_request && (REG(s, 0x1a00 + c * 4) & 1);
}

static void dma_channel_suspend_update(TC4xDmaState *s)
{
    bool ack = s->channel_suspend_request;

    if (dma_sparse_maintenance && !ack) {
        /* Each original iteration writes false in this case. No GPIO or
         * clock condition changes between raw register array assignments. */
        memset(&REG(s, 0x1c00), 0, s->channels * sizeof(uint32_t));
        if (dma_sparse_verify) {
            for (unsigned c = 0; c < s->channels; c++) {
                assert(!dma_channel_suspend_requested(s, c));
                assert(REG(s, 0x1c00 + c * 4) == 0);
            }
            dma_sparse_suspend_fast++;
        }
        qemu_set_irq(s->suspend_ack, false);
        return;
    }
    for (unsigned c = 0; c < s->channels; c++) {
        bool requested = dma_channel_suspend_requested(s, c);
        bool suspended = requested && !dma_channel_active(s, c);

        REG(s, 0x1c00 + c * 4) = suspended;
        if (requested && !suspended) {
            ack = false;
        }
    }
    qemu_set_irq(s->suspend_ack, ack);
}

/* UM 9.3.8: EDIS masks hardware sleep and shutdown requests only. */
static bool dma_stop_requested(TC4xDmaState *s)
{
    return (REG(s, 0) & 1) ||
           (!(REG(s, 0) & 8) && (s->sleep_request || s->shutdown_request));
}

static bool dma_control_pending_reference(TC4xDmaState *s)
{
    if (!dma_stop_requested(s) && s->icu_pending) {
        return true;
    }
    for (unsigned c = 0; c < s->channels; c++) {
        if ((TSR(s, c) & 1) && !dma_channel_active(s, c)) {
            return true;
        }
    }
    return false;
}

static bool dma_control_pending_grouped(TC4xDmaState *s)
{
    if (!dma_stop_requested(s) && s->icu_pending) {
        return true;
    }
    for (unsigned c = 0; c < s->channels; c++) {
        if (c + 4 <= s->channels) {
            uint64_t a, b;
            memcpy(&a, &TSR(s, c), sizeof(a));
            memcpy(&b, &TSR(s, c + 2), sizeof(b));
            /* Both 32-bit word bit-zero positions, independent of host order. */
            if (!((a | b) & UINT64_C(0x0000000100000001))) {
                c += 3;
                continue;
            }
        }
        if ((TSR(s, c) & 1) && !dma_channel_active(s, c)) {
            return true;
        }
    }
    return false;
}

static bool dma_control_pending(TC4xDmaState *s)
{
    bool result;
    if (!dma_sparse_maintenance) {
        return dma_control_pending_reference(s);
    }
    result = dma_control_pending_grouped(s);
    if (dma_sparse_verify) {
        assert(result == dma_control_pending_reference(s));
        dma_sparse_control_checks++;
    }
    return result;
}

static int dma_next_channel_reference(TC4xDmaState *s)
{
    for (unsigned c = s->channels; c--;) {
        if (s->pending[c] && !(TSR(s, c) & 0x301) &&
            !dma_channel_active(s, c) &&
            !dma_channel_suspend_requested(s, c)) {
            return c;
        }
    }
    return -1;
}

/* Isolated default-off optimization. Read existing pending bytes in groups;
 * skip only an entirely empty group. No derived state or migration changes.
 * All nonempty groups retain descending priority and the original checks. */
static bool dma_scan_fast, dma_scan_verify;
static uint64_t dma_scan_checks, dma_scan_skipped;

static void dma_scan_dump(void)
{
    fprintf(stderr, "DMASCAN checks=%"PRIu64" skipped=%"PRIu64"\n",
            dma_scan_checks, dma_scan_skipped);
}

static void __attribute__((constructor)) dma_scan_init(void)
{
    dma_scan_fast = getenv("TC4X_DMA_SCAN_FAST") != NULL;
    dma_scan_verify = getenv("TC4X_DMA_SCAN_VERIFY") != NULL;
    if (dma_scan_verify) {
        atexit(dma_scan_dump);
    }
}

static int dma_next_channel_grouped(TC4xDmaState *s)
{
    unsigned top = s->channels;

    QEMU_BUILD_BUG_ON(sizeof(s->pending[0]) != 1);
    while (top) {
        unsigned base = top >= 8 ? top - 8 : 0;

        if (top - base == 8) {
            uint64_t occupied;

            /* memcpy is alignment/alias safe; byte order is immaterial. */
            memcpy(&occupied, &s->pending[base], sizeof(occupied));
            if (!occupied) {
                if (dma_scan_verify) {
                    dma_scan_skipped += 8;
                }
                top = base;
                continue;
            }
        }
        for (unsigned c = top; c-- > base;) {
            if (s->pending[c] && !(TSR(s, c) & 0x301) &&
                !dma_channel_active(s, c) &&
                !dma_channel_suspend_requested(s, c)) {
                return c;
            }
        }
        top = base;
    }
    return -1;
}

static int dma_next_channel(TC4xDmaState *s)
{
    int result;

    if (!dma_scan_fast) {
        return dma_next_channel_reference(s);
    }
    result = dma_next_channel_grouped(s);
    if (dma_scan_verify) {
        /* Both functions are read-only. Verify every real selection, including
         * no eligible channel, reset, suspend, and migration reconstruction. */
        assert(result == dma_next_channel_reference(s));
        dma_scan_checks++;
    }
    return result;
}

/* Draft only: three independent functional intervals (ME0, ME1, control).
 * Period/fraction use QEMU's 2^-32 ns units; this is not a silicon bus model. */
static void dma_phase_clear(TC4xDmaState *s, unsigned n)
{
    s->phase_active[n] = false;
    s->phase_remaining[n] = s->phase_fraction[n] = 0;
    s->phase_period[n] = 0;
    s->phase_epoch[n] = dma_phase_now(s);
}

static void dma_phase_start(TC4xDmaState *s, unsigned n)
{
    dma_phase_clear(s, n);
    s->phase_active[n] = true;
    s->phase_remaining[n] = 8;
    s->phase_period[n] = clock_get(s->fclock);
}

static void dma_phase_sync(TC4xDmaState *s, unsigned n)
{
    int64_t now = dma_phase_now(s);

    if (s->phase_active[n] && s->phase_period[n] && clock_get(s->fclock)) {
        uint64_t elapsed = MAX(now - s->phase_epoch[n], 0);
        uint64_t lo = elapsed << 32, hi = elapsed >> 32;

        lo += s->phase_fraction[n];
        hi += lo < s->phase_fraction[n];
        if (hi >= s->phase_period[n]) {
            s->phase_remaining[n] = s->phase_fraction[n] = 0;
        } else {
            uint64_t fraction = divu128(&lo, &hi, s->phase_period[n]);

            if (lo >= s->phase_remaining[n]) {
                s->phase_remaining[n] = s->phase_fraction[n] = 0;
            } else {
                s->phase_remaining[n] -= lo;
                s->phase_fraction[n] = fraction;
            }
        }
    }
    s->phase_epoch[n] = now;
}

static int64_t dma_phase_deadline(TC4xDmaState *s, unsigned n)
{
    uint64_t period = clock_get(s->fclock), lo, hi, ns;
    int64_t now = dma_phase_now(s);

    assert(period && s->phase_active[n]);
    if (s->phase_period[n] && s->phase_period[n] != period) {
        mulu64(&lo, &hi, s->phase_fraction[n], period);
        divu128(&lo, &hi, s->phase_period[n]);
        s->phase_fraction[n] = lo;
    }
    s->phase_period[n] = period;
    s->phase_epoch[n] = now;
    mulu64(&lo, &hi, s->phase_remaining[n], period);
    hi -= lo < s->phase_fraction[n];
    lo -= s->phase_fraction[n];
    ns = (hi << 32) + (lo >> 32) + !!(lo & UINT32_MAX);
    return now + MIN((uint64_t)(INT64_MAX - now), MAX(1, ns));
}


static void dma_schedule(TC4xDmaState *s)
{
    int64_t deadline = INT64_MAX;
    bool active = s->me_channel[0] != DMA_ME_IDLE ||
                  s->me_channel[1] != DMA_ME_IDLE;
    bool control;

    if (s->dispatching) {
        return;
    }
    dma_channel_suspend_update(s);
    control = dma_control_pending(s);
    if (!control) {
        s->control_deadline = -1;
        dma_phase_clear(s, 2);
    }
    /* Software disable and unmasked hardware requests stop new dispatch
     * immediately. DISS follows the transfer/interrupt drain. Removing the
     * last request resumes queued work without modifying software DISR. */
    if (!dma_stop_requested(s)) {
        REG(s, 0) &= ~2U;
    }
    if (dma_stop_requested(s) && !active && !control) {
        REG(s, 0) |= 2;
    }
    if ((REG(s, 0) & 2) || !clock_get(s->fclock)) {
        timer_del(s->timer);
        tc4x_peripheral_sync_set_deadline(s, -1);
        return;
    }
    /* UM 9.3.3.3: load the highest pending channel onto the highest idle ME.
     * Once loaded, higher-priority requests wait for a transfer boundary. */
    for (unsigned me = 2; me--;) {
        if (s->me_channel[me] == DMA_ME_IDLE && !dma_stop_requested(s)) {
            int c = dma_next_channel(s);

            if (c >= 0) {
                s->me_channel[me] = c;
                dma_me_capture(s, me, c);
                dma_phase_start(s, me);
                s->me_deadline[me] = dma_phase_deadline(s, me);
                dma_diag_record(s, c, "me-armed", me, 0);
            }
        }
        if (s->me_channel[me] != DMA_ME_IDLE) {
            if (s->me_deadline[me] < 0) {
                if (!s->phase_active[me]) {
                    dma_phase_start(s, me);
                }
                s->me_deadline[me] = dma_phase_deadline(s, me);
            }
            deadline = MIN(deadline, s->me_deadline[me]);
        }
    }
    if (control) {
        if (s->control_deadline < 0) {
            if (!s->phase_active[2]) {
                dma_phase_start(s, 2);
            }
            s->control_deadline = dma_phase_deadline(s, 2);
        }
        deadline = MIN(deadline, s->control_deadline);
    }
    if (deadline == INT64_MAX) {
        timer_del(s->timer);
        tc4x_peripheral_sync_set_deadline(s, -1);
    } else {
        /* Keep the planned deadline in the shared timer queue. Moving an
         * overdue event to callback arrival time defers it beyond the time
         * sampled by timerlist_run_timers(), breaking same-pass QSPI -> DMA
         * completion even when all phases have already elapsed. */
        timer_mod(s->timer, deadline);
        tc4x_peripheral_sync_set_deadline(s, deadline);
    }
    if (dma_short_coalesce_ns && !dma_coalescing && current_cpu &&
        !icount_enabled()) {
        /* Keep the ordinary planned deadlines. Batch only work that has
         * already elapsed, including dependent peripheral transactions. */
        int64_t limit = tc4x_peripheral_time_ns();

        dma_coalescing = true;
        for (unsigned budget = 0; budget < 64; budget++) {
            int64_t due = s->control_deadline < 0 ?
                          INT64_MAX : s->control_deadline;

            for (unsigned me = 0; me < 2; me++) {
                if (s->me_channel[me] != DMA_ME_IDLE &&
                    s->me_deadline[me] >= 0) {
                    due = MIN(due, s->me_deadline[me]);
                }
            }
            if (due > limit) {
                break;
            }
            timer_del(s->timer);
            int64_t previous = tc4x_peripheral_time_enter(due);
            dma_step(s, due);
            tc4x_peripheral_time_leave(previous);
        }
        dma_coalescing = false;
    }
}

static void dma_record_error(TC4xDmaState *s, unsigned c, uint32_t error)
{
    unsigned p = HRR(s, c) & 0xf;
    TSR(s, c) &= ~2U;
    if ((HRR(s, c) & 0x10) && p < s->channels / 8) {
        uint32_t *status = &RP(s, p, 0x48);
        if (*status & 0xffff0000) {
            *status |= 1U << 18;
        }
        *status = (*status & ~0x7fU) | error | c;
        if ((error & RP(s, p, 0x44) & 0x04030000) ||
            (error & 0x03080000) ||
            ((error & 0xf8000000) && (TSR(s, c) & (1U << 4)))) {
            qemu_irq_pulse(s->irq[128 + p]);
        }
    } else {
        if (REG(s, 0x84) & 0x10000) {
            REG(s, 0x84) |= 1U << 18;
        }
        REG(s, 0x84) = (REG(s, 0x84) & ~0x7fU) | (1U << 16) | c;
        if (TSR(s, c) & (1U << 4)) {
            qemu_irq_pulse(s->irq[144]);
        }
    }
    dma_update_irqs(s);
}

static void dma_error(TC4xDmaState *s, unsigned c, uint32_t error)
{
    s->pending[c] = false;
    TSR(s, c) &= ~8U;
    dma_record_error(s, c, error);
}

static void dma_request(TC4xDmaState *s, unsigned c)
{
    unsigned p = HRR(s, c) & 0xf;
    uint32_t cfg = CH(s, c, 0x14), adicr = CH(s, c, 0x10);
    dma_diag_record(s, c, "request", 0, 0);
    unsigned shadow = (adicr >> 16) & 0xf;
    bool pattern = (cfg & 0x03000000) != 0;
    bool conditional = shadow == 15;

    if (s->pending[c] || (TSR(s, c) & 1)) {
        TSR(s, c) |= 4; /* Transaction request lost. */
        dma_record_error(s, c, 1U << 28);
        return;
    }
    if (!(HRR(s, c) & 0x10) || p >= s->channels / 8 ||
        !(RP(s, p, 0x30) & (1U << 31))) {
        TSR(s, c) |= 4;
        dma_error(s, c, 1U << 31);
        return;
    }
    if (shadow == 3 || shadow == 4 || shadow == 7 ||
        ((adicr & (1U << 22)) && (((cfg >> 21) & 7) > 2 || pattern ||
                                 dma_double_buffered(adicr) || conditional)) ||
        (conditional && ((cfg & 0x03e70000) ||
                         (CH(s, c, 8) >= 0x80000000 &&
                          CH(s, c, 8) < 0xa0000000))) ||
        (pattern && (((cfg >> 21) & 7) > 2 || (cfg & 0x10070000) ||
                     shadow >= 8 ||
                     (CH(s, c, 8) >= 0x80000000 && CH(s, c, 8) < 0xa0000000))) ||
        ((cfg >> 21) & 7) == 7) {
        qemu_log_mask(LOG_UNIMP, "tc4x-dma: unsupported channel %u mode\n", c);
        dma_error(s, c, 1U << 19);
        return;
    }
    if (dma_double_buffered(adicr) && s->buffer_full[c]) {
        TSR(s, c) |= 4;
        dma_error(s, c, 1U << 27);
        return;
    }
    if (!(CH(s, c, 0x1c) & 0x3fff)) {
        /* iLLD specifies TREL=0 as one transfer. */
        CH(s, c, 0x1c) |= MAX(1, cfg & 0x3fff);
        if ((shadow == 5 || shadow == 6) && CH(s, c, 0x18)) {
            CH(s, c, shadow == 5 ? 8 : 0xc) = CH(s, c, 0x18);
        }
    }
    s->pending[c] = true;
    TSR(s, c) |= 8;
    dma_schedule(s);
}

static void dma_external_request(TC4xDmaState *s, unsigned c)
{
    dma_diag_record(s, c, "external", 0, 0);
    unsigned p = HRR(s, c) & 0xf;

    if (!(HRR(s, c) & 0x10) || p >= s->channels / 8) {
        TSR(s, c) |= 4;
        dma_error(s, c, 0);
    } else if (TSR(s, c) & 2) {
        dma_request(s, c);
    } else if (RP(s, p, 0x44) & (1U << 29)) {
        TSR(s, c) |= 4;
        dma_record_error(s, c, 1U << 29);
    }
}

static bool dma_daisy_enabled(TC4xDmaState *s, unsigned c)
{
    /* UM 9.3.3.2.5 / Fig. 109: PRSEL controls this channel's output. */
    return c && (CH(s, c, 0x14) & (1U << 28));
}

static void dma_raise_irq(TC4xDmaState *s, unsigned c)
{
    /* Figs. 115..119 route event strobes; sticky status is not an IRQ level. */
    qemu_irq_pulse(s->irq[c]);
    s->channel_irq[c] = false;
    s->irq_level[c] = false;
}

static void dma_interrupt(TC4xDmaState *s, unsigned c)
{
    CH(s, c, 0x1c) |= ICH;
    if (!dma_daisy_enabled(s, c)) {
        dma_raise_irq(s, c);
    }
}

static bool dma_pattern_match(TC4xDmaState *s, unsigned c,
                              const uint8_t *data, unsigned width)
{
    unsigned selection = (CH(s, c, 0x14) >> 24) & 7;
    unsigned mode = selection & 3;
    uint32_t pattern = RP(s, HRR(s, c) & 0xf, selection & 4 ? 0x3c : 0x38);
    bool previous = (CH(s, c, 0x1c) & (1U << 15)) != 0;
    bool match, next;

    if (!mode) {
        return false;
    }
    if (width == 4) {
        uint32_t value = ldl_le_p(data);

        return mode == 1 ? (uint16_t)value == (uint16_t)pattern :
               mode == 2 ? value >> 16 == pattern >> 16 : value == pattern;
    }
    if (width == 1) {
        bool first = !((data[0] ^ pattern) & ~(pattern >> 16) & 0xff);
        bool second = !((data[0] ^ (pattern >> 8)) & ~(pattern >> 24) & 0xff);

        if (mode != 3) {
            return mode == 1 ? first : second;
        }
        match = first && previous;
        next = second;
    } else {
        bool aligned = !((lduw_le_p(data) ^ pattern) & ~(pattern >> 16) & 0xffff);
        bool increment = CH(s, c, 0x10) & 8;
        bool first = !((data[1] ^ pattern) & ~(pattern >> 16) & 0xff);
        bool second = !((data[0] ^ (pattern >> 8)) & ~(pattern >> 24) & 0xff);

        if (mode == 1) {
            return aligned;
        }
        match = (increment ? second : first) && previous;
        match |= mode == 3 && aligned;
        next = increment ? first : second;
    }
    CH(s, c, 0x1c) = (CH(s, c, 0x1c) & ~(1U << 15)) | (next << 15);
    return match;
}

static void dma_daisy_request(TC4xDmaState *s, unsigned c)
{
    if (!dma_daisy_enabled(s, c)) {
        return;
    }
    if (!(HRR(s, c - 1) & 0x10) ||
        (HRR(s, c - 1) & 0x1f) != (HRR(s, c) & 0x1f)) {
        TSR(s, c) |= 4;
        dma_record_error(s, c, 1U << 30);
    } else {
        /* Fig. 109: internal daisy requests bypass the HTRE hardware gate. */
        dma_request(s, c - 1);
    }
}

/* CRC input is MSB first within each word, or within a sub-word move. */
static uint32_t dma_data_crc(uint32_t crc, const uint8_t *data,
                             unsigned width, bool swap)
{
    uint8_t bytes[64];
    unsigned group = MIN(width, 4);

    for (unsigned i = 0; i < width; i++) {
        bytes[i] = data[swap ? i : (i & ~(group - 1)) + group - 1 - i % group];
    }
    return crc32(crc, bytes, width);
}

static uint32_t dma_address_crc(uint32_t crc, uint32_t address)
{
    uint8_t bytes[4];

    stl_be_p(bytes, address);
    return crc32(crc, bytes, sizeof(bytes));
}

static MemTxAttrs dma_transaction_attrs(TC4xDmaState *s, unsigned c)
{
    uint32_t mode = RP(s, HRR(s, c) & 15, 0x30);

    /* RP.MODE drives privilege, CS, VM/PRS validity and the TAG pool offset.
     * TAGOFF selects one of eight tags; it is not the RP/channel number. */
    return (MemTxAttrs) {
        .user = !(mode & 1),
        .secure = !!(mode & 2),
        .requester_id = s->tag_base + extract32(mode, 24, 3),
        .pid = extract32(mode, 16, 8),
    };
}

static void dma_load_link(TC4xDmaState *s, unsigned c, unsigned mode,
                          uint32_t next)
{
    uint32_t words[8];
    uint8_t data[32];
    uint32_t old_status = CH(s, c, 0x1c);
    bool event = false;

    /* Stage the complete TCS so an unreadable link cannot start a partial TCS. */
    if ((next & 31) || address_space_read(&address_space_memory, next,
                          dma_transaction_attrs(s, c),
                          data, sizeof(data)) != MEMTX_OK) {
        dma_error(s, c, 1U << 26);
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
        words[i] = ldl_le_p(data + i * 4);
    }
    if (mode == 14 && CH(s, c, 4) != words[1]) {
        dma_error(s, c, 1U << 25);
        return;
    }
    if (mode == 12) {
        CH(s, c, 0) = CH(s, c, 4) = 0;
    } else if (mode == 15) {
        /* CONLL uses SDCRC as a branch pointer, retaining only the data CRC. */
        CH(s, c, 4) = words[1];
    }
    /* ACCLL/CHKLL retain both CRCs, including when loading a terminal TCS. */
    for (unsigned i = 2; i < 7; i++) {
        CH(s, c, i * 4) = words[i];
    }
    CH(s, c, 0x10) &= 0xff7fffff;
    CH(s, c, 0x14) &= 0x1fff3fff;
    CH(s, c, 0x1c) = words[7] & 0x00cfbfff;
    if ((words[7] & ICH) && (words[7] & (1U << 26))) {
        CH(s, c, 0x1c) = (CH(s, c, 0x1c) & ~ICH) | (old_status & ICH);
    } else {
        s->channel_irq[c] = false;
        event = (words[7] & ICH) && (words[4] & (1U << 27)) &&
                !dma_daisy_enabled(s, c);
    }
    for (unsigned bit = 16; bit <= 17; bit++) {
        uint32_t flag = 1U << bit;

        if (words[7] & flag) {
            if (words[7] & (1U << 25)) {
                CH(s, c, 0x1c) = (CH(s, c, 0x1c) & ~flag) |
                                (old_status & flag);
            } else if (words[4] & (1U << (bit + 8))) {
                event = true;
            }
        }
    }
    if (event) {
        dma_raise_irq(s, c);
    }
    /* A terminal non-list TCS is loaded but never auto-started. */
    if ((words[7] & (1U << 31)) && ((words[4] >> 16) & 0xf) >= 12) {
        dma_request(s, c);
    }
}

static uint32_t dma_next_address(uint32_t addr, uint32_t adicr,
                                 unsigned width, bool dest, bool *wrapped)
{
    unsigned shift = dest ? 4 : 0;
    unsigned step = width << ((adicr >> shift) & 7);
    uint32_t next = addr + ((adicr & (8U << shift)) ? step : -step);

    *wrapped = false;
    if (adicr & (1U << (dest ? 21 : 20))) {
        unsigned bits = (adicr >> (dest ? 12 : 8)) & 0xf;
        uint32_t mask = (1U << bits) - 1;
        *wrapped = ((addr ^ next) & ~mask) != 0;
        next = (addr & ~mask) | (next & mask);
    }
    return next;
}

static MemTxResult dma_me_bus_access(TC4xDmaState *s, unsigned c,
                                     uint32_t address, uint8_t *data,
                                     unsigned size, bool write)
{
    unsigned me = s->me_channel[1] == c ? 1 : 0;
    MemTxResult result;

    assert(s->me_channel[me] == c);
    dma_me_capture(s, me, c);
    ME_SR(s, me) |= write ? 0x10 : 1;
    dma_diag_record(s, c, write ? "bus-write" : "bus-read", address, size);
    result = address_space_rw(&address_space_memory, address,
                             dma_transaction_attrs(s, c), data, size, write);
    ME_SR(s, me) &= ~0x11U;
    return result;
}

/* FPI bursts wrap in 32-bit beats; SRI bursts wrap in 64-bit beats. */
static MemTxResult dma_bus_move(TC4xDmaState *s, unsigned c,
                                uint32_t address, uint8_t *data,
                                unsigned width, bool write)
{
    unsigned beat = MIN(width, address >= 0xe0000000 ? 4 : 8);

    if ((address & (beat - 1)) || (address >= 0xe0000000 && width > 32)) {
        return MEMTX_ERROR;
    }
    for (unsigned offset = 0; offset < width; offset += beat) {
        uint32_t ea = (address & ~(width - 1)) |
                      ((address + offset) & (width - 1));
        MemTxResult result = dma_me_bus_access(s, c, ea,
                                                data + offset, beat, write);
        if (result != MEMTX_OK) {
            return result;
        }
    }
    return MEMTX_OK;
}

static void dma_transfer(TC4xDmaState *s, unsigned c)
{
    static const unsigned moves[] = { 1, 2, 4, 8, 16, 3, 5, 9 };
    uint32_t cfg = CH(s, c, 0x14), adicr = CH(s, c, 0x10);
    unsigned width = 1U << ((cfg >> 21) & 7);
    unsigned count = CH(s, c, 0x1c) & 0x3fff;
    uint8_t data[64], read_buffer[32];
    uint32_t buffer_address = 0;
    bool buffer_valid = false;
    bool pattern_match = false;
    bool double_buffer = dma_double_buffered(adicr);
    bool conditional = ((adicr >> 16) & 15) == 15;
    bool branch = false;
    uint32_t next = CH(s, c, 0x18);
    unsigned source_reg = dma_address_register(s, c, false);
    unsigned dest_reg = dma_address_register(s, c, true);
    uint32_t last_destination = CH(s, c, dest_reg);

    if (width > sizeof(data) || !count) {
        dma_error(s, c, 1U << 19);
        return;
    }
    for (unsigned m = 0; m < moves[(cfg >> 16) & 7]; m++) {
        bool swrap, dwrap;
        uint32_t source = CH(s, c, source_reg), source_crc = source;
        MemTxResult result;

        last_destination = CH(s, c, dest_reg);
        /* The ME read buffer is invalidated at the start of each transfer. */
        if (width <= 16 && source >= 0x80000000 && source < 0xa0000000) {
            source_crc = source & ~31U;
            result = MEMTX_OK;
            if (source & (MIN(width, 8) - 1)) {
                result = MEMTX_ERROR;
            } else if (!buffer_valid || buffer_address != source_crc) {
                buffer_address = source_crc;
                result = dma_me_bus_access(s, c, source_crc,
                                           read_buffer, sizeof(read_buffer), false);
                buffer_valid = result == MEMTX_OK;
            }
            if (result == MEMTX_OK) {
                for (unsigned i = 0; i < width; i++) {
                    unsigned offset = (source & (32 - width)) |
                                      ((source + i) & (width - 1));
                    data[i] = read_buffer[offset];
                }
            }
        } else {
            result = dma_bus_move(s, c, source, data, width, false);
        }
        if (result != MEMTX_OK) {
            /* UM 9.3.4.4.3: skip the write, but finish the transaction. */
            dma_record_error(s, c, 1U << 16);
        } else {
            pattern_match = dma_pattern_match(s, c, data, width);
            if (conditional) {
                uint32_t pattern = RP(s, HRR(s, c) & 15,
                                       cfg & (1U << 26) ? 0x3c : 0x38);
                bool first = !((data[0] ^ pattern) & ~(pattern >> 16) & 0xff);
                bool second = !((data[0] ^ (pattern >> 8)) &
                                ~(pattern >> 24) & 0xff);

                branch = first || second;
                if (!first && second) {
                    next = CH(s, c, 4);
                }
            }
            CH(s, c, 0) = dma_data_crc(CH(s, c, 0), data, width,
                                       cfg & (1U << 27));
            if (!double_buffer && !conditional) {
                CH(s, c, 4) = dma_address_crc(CH(s, c, 4), source_crc);
            }
            /* SWAP changes CRC ordering, never the transferred payload. */
            result = dma_bus_move(s, c, last_destination, data, width, true);
            if (result != MEMTX_OK) {
                dma_record_error(s, c, 1U << 17);
            } else if (!double_buffer && !conditional) {
                CH(s, c, 4) = dma_address_crc(CH(s, c, 4), last_destination);
            }
        }
        CH(s, c, source_reg) = dma_next_address(CH(s, c, source_reg), adicr,
                                               width, false, &swrap);
        CH(s, c, dest_reg) = dma_next_address(CH(s, c, dest_reg), adicr,
                                             width, true, &dwrap);
        if (swrap) {
            CH(s, c, 0x1c) |= 1U << 16;
        }
        if (dwrap) {
            CH(s, c, 0x1c) |= 1U << 17;
        }
        if ((swrap && (adicr & (1U << 24))) ||
            (dwrap && (adicr & (1U << 25)))) {
            dma_raise_irq(s, c);
        }
    }
    if (count == 1 && (adicr & (1U << 22))) {
        bool increment = adicr & (1U << 7);
        unsigned bits = (adicr & (1U << 21)) ?
                        MAX(2, (adicr >> 12) & 15) : 2;
        uint32_t boundary = last_destination & ~((1U << bits) - 1);
        uint32_t stamp_address = increment ? boundary + (1U << bits) :
                                            boundary - 4;
        uint8_t stamp[4];

        dma_time_sync(s);
        stl_le_p(stamp, REG(s, 0x80));
        if (dma_bus_move(s, c, stamp_address, stamp, 4, true) != MEMTX_OK) {
            dma_record_error(s, c, 1U << 17);
        } else {
            /* Successful timestamp addresses contribute, but never the data. */
            CH(s, c, 4) = dma_address_crc(CH(s, c, 4), stamp_address);
        }
        if (!(adicr & (1U << 21)) &&
            ((CH(s, c, 0xc) & ~3U) == stamp_address)) {
            unsigned step = MAX(8, (2 * width) << ((adicr >> 4) & 7));
            CH(s, c, 0xc) = last_destination + (increment ? step : -step);
        }
    }
    count--;
    CH(s, c, 0x1c) = (CH(s, c, 0x1c) & ~0x3fffU) | count;
    if ((adicr & (1U << 26)) || count == adicr >> 28) {
        CH(s, c, 0x1c) |= ICH;
    }
    if (pattern_match) {
        CH(s, c, 0x1c) |= 1U << 19;
        TSR(s, c) &= ~10U;
        s->pending[c] = false;
        dma_raise_irq(s, c);
        /* Keep SADR/DADR and SHADR at the matching move, including RO shadow. */
        return;
    }
    if ((adicr & (1U << 26)) || count == adicr >> 28) {
        if (adicr & (1U << 27)) {
            dma_interrupt(s, c);
        }
    }
    if (!count || branch || !(cfg & (1U << 19))) {
        s->pending[c] = false;
        TSR(s, c) &= ~8U;
    }
    if ((!count || branch) && !(cfg & (1U << 20))) {
        TSR(s, c) &= ~2U;
    }
    if (double_buffer) {
        if (s->switch_pending[c] ||
            (!count && (adicr & (1U << 16)) &&
             !(CH(s, c, 0x1c) & FROZEN))) {
            dma_switch_buffer(s, c);
        } else if (!count) {
            s->buffer_full[c] = true;
            TSR(s, c) |= 4;
            dma_record_error(s, c, 1U << 27);
        }
    }
    if (!count || branch) {
        dma_daisy_request(s, c);
    }
    if (!count && (((adicr >> 16) & 0xf) == 1 ||
                   ((adicr >> 16) & 0xf) == 2)) {
        unsigned address = ((adicr >> 16) & 0xf) == 1 ? 8 : 0xc;

        CH(s, c, address) = CH(s, c, 0x18);
        CH(s, c, 0x18) = 0;
    }
    if ((!count || branch) && ((adicr >> 16) & 0xf) >= 12) {
        dma_load_link(s, c, (adicr >> 16) & 0xf, next);
    }
}

static void dma_step(TC4xDmaState *s, int64_t now)
{
    bool control = s->control_deadline >= 0 && s->control_deadline <= now;

    s->dispatching = true;
    /* Finish all due engines before admitting any new requests. Mark an
     * engine idle only after its transfer (including linked TCS/IRQ) ends. */
    for (unsigned me = 2; me--;) {
        unsigned c = s->me_channel[me];

        if (c != DMA_ME_IDLE && s->me_deadline[me] >= 0 &&
            s->me_deadline[me] <= now) {
            dma_transfer(s, c);
            dma_me_capture(s, me, c);
            s->me_channel[me] = DMA_ME_IDLE;
            s->me_deadline[me] = -1;
            dma_phase_clear(s, me);
            if (TSR(s, c) & 0x100) {
                TSR(s, c) |= 0x200;
            }
        }
    }
    if (control) {
        unsigned c = s->ir ? FIELD_EX32(s->ir->lwsr[s->tos], LWSR, PN) : s->channels;
        dma_diag_record(s, c, "icu-due", 0, s->icu_pending);
        s->control_deadline = -1;
        dma_phase_clear(s, 2);
    }
    if (control && !dma_stop_requested(s) && s->icu_pending && s->ir) {
        uint32_t winner = s->ir->lwsr[s->tos];
        unsigned c = FIELD_EX32(winner, LWSR, PN);
        unsigned p = c < s->channels ? HRR(s, c) & 0xf : 0;
        bool cs = FIELD_EX32(winner, LWSR, CS);

        /* Acknowledge even invalid channel numbers and mismatched CS groups. */
        if (winner & R_LWSR_VALID_MASK) {
            tc4x_ir_irq_acknowledge(s->ir, FIELD_EX32(winner, LWSR, ID),
                                       s->tos);
            if (c < s->channels) {
                if (!(HRR(s, c) & 0x10) || p >= s->channels / 8 ||
                    cs == !!(RP(s, p, 0x30) & 2)) {
                    dma_external_request(s, c);
                }
            }
        }
    }
    for (unsigned c = 0; c < s->channels; c++) {
        if ((TSR(s, c) & 1) && !dma_channel_active(s, c)) {
            uint32_t adicr = CH(s, c, 0x10);

            /* UM 9.3.3.4.1: reset state, not the whole configuration TCS. */
            CH(s, c, 8) = adicr & (1U << 20) ?
                CH(s, c, 8) & ~((1U << ((adicr >> 8) & 15)) - 1) : 0;
            CH(s, c, 0xc) = adicr & (1U << 21) ?
                CH(s, c, 0xc) & ~((1U << ((adicr >> 12) & 15)) - 1) : 0;
            CH(s, c, 0x14) &= ~(1U << 28); /* PRSEL */
            CH(s, c, 0x18) = 0;
            CH(s, c, 0x1c) = 0;
            TSR(s, c) &= 0x30; /* Preserve ETRL and WWC. */
            s->pending[c] = false;
            s->channel_irq[c] = false;
            s->switch_pending[c] = false;
            s->buffer_full[c] = false;
        }
    }
    dma_update_irqs(s);
    s->dispatching = false;
    dma_schedule(s);
}

/* Commit only phases whose planned deadline has elapsed. CPU MMIO and
 * GPIO can run before the main loop dispatches an already expired timer.
 * Use the phase's deadline when chaining work, not callback arrival time. */
static void dma_sync(TC4xDmaState *s)
{
    int64_t now = tc4x_peripheral_time_ns();
    unsigned budget;

    if (s->syncing || s->dispatching || (REG(s, 0) & 2) ||
        !clock_get(s->fclock)) {
        return;
    }
    s->syncing = true;
    /* Bound catch-up for cyclic lists; leave residual work on the timer. */
    for (budget = 0; budget < 256; budget++) {
        int64_t due = s->control_deadline < 0 ? INT64_MAX : s->control_deadline;

        for (unsigned me = 0; me < 2; me++) {
            if (s->me_channel[me] != DMA_ME_IDLE && s->me_deadline[me] >= 0) {
                due = MIN(due, s->me_deadline[me]);
            }
        }
        if (due > now) {
            break;
        }
        s->sync_time = due;
        timer_del(s->timer);
        int64_t previous = tc4x_peripheral_time_enter(due);
        dma_step(s, due);
        tc4x_peripheral_time_leave(previous);
        if ((REG(s, 0) & 2) || !clock_get(s->fclock)) {
            break;
        }
    }
    /* A cyclic list may still have an arbitrarily large backlog. Yield only
     * when the catch-up budget was actually exhausted; preserve the private
     * phase deadlines for the next dispatch. Never fire a future phase early. */
    if (budget == 256 && timer_pending(s->timer) &&
        timer_expire_time_ns(s->timer) <= now) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
    }
    s->syncing = false;
}

static void dma_tick(void *opaque)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    dma_sync(opaque);
}

static void dma_sync_device(void *opaque)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    dma_sync(opaque);
}

static uint32_t dma_reg_mask(TC4xDmaState *s, hwaddr off)
{
    static const uint32_t accen[] = {
        UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
    };

    if (off >= 0x1000 && off < 0x1000 + s->channels / 8 * 0x80) {
        unsigned sub = off & 0x7f;
        if (sub < 0x18) {
            return accen[sub / 4];
        }
        switch (sub) {
        case 0x20: return 0x7fff0007; /* PROT, handled by strobes. */
        case 0x30: return 0x87ff0003;
        case 0x38: case 0x3c: return UINT32_MAX;
        case 0x40: case 0x48: case 0x4c: return 0;
        case 0x44: return 0x24030000;
        }
    }
    if (off >= 0x2000 && off < 0x2000 + s->channels * 0x20) {
        switch (off & 0x1f) {
        case 0x10: return 0xff7fffff;
        case 0x14: return 0x1fff3fff;
        case 0x1c: return 0x00800000;
        default: return UINT32_MAX;
        }
    }
    if (off >= 0x1800 && off < 0x1800 + s->channels * 4) {
        return 0x1f;
    }
    if (off >= 0x1a00 && off < 0x1a00 + s->channels * 4) {
        return 1;
    }
    if (off >= 0x1c00 && off < 0x1c00 + s->channels * 4) {
        return 0;
    }
    if (off >= 0x1e00 && off < 0x1e00 + s->channels * 4) {
        return 0x30;
    }
    if (off >= 0x40 && off < 0x78 && (off & 0x1f) < 0x18) {
        return accen[(off & 0x1f) / 4];
    }
    switch (off) {
    case 0: return 9;
    case 4: return 0x400f;
    case 8: case 0x84: case 0x88: case 0x90: return 0;
    case 0x24: return 0x7fff0007;
    case 0x28: return 0x7fff0f07;
    case 0x80: return UINT32_MAX;
    case 0x8c: return 0x0f000000;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-dma: register 0x%" HWADDR_PRIx
                      " not implemented\n", off);
        return 0;
    }
}

static bool dma_prot_register(TC4xDmaState *s, hwaddr off)
{
    return off == 0x24 || off == 0x28 ||
           (off >= 0x1000 && off < 0x1000 + s->channels / 8 * 0x80 &&
            (off & 0x7f) == 0x20);
}

static bool dma_channel_assigned(TC4xDmaState *s, unsigned c)
{
    return (HRR(s, c) & 0x10) && (HRR(s, c) & 15) < s->channels / 8;
}

static bool dma_hrr_allowed(TC4xDmaState *s, unsigned c, uint32_t value,
                            MemTxAttrs attrs)
{
    unsigned old_rp = HRR(s, c) & 15, rp = value & 15;

    /* Table 640: halt does not make a pending transaction assignable. */
    if (s->pending[c] || (TSR(s, c) & 3)) {
        return false;
    }
    if (HRR(s, c) & 0x10) {
        return dma_channel_assigned(s, c) &&
               (!(value & 0x10) || rp == old_rp) &&
               tricore_prot_unlocked(RP(s, old_rp, 0x20), attrs);
    }
    if (value & 0x10) {
        return rp < s->channels / 8 &&
               tricore_prot_unlocked(RP(s, rp, 0x20), attrs);
    }
    for (unsigned p = 0; p < s->channels / 8; p++) {
        if (tricore_prot_unlocked(RP(s, p, 0x20), attrs)) {
            return true;
        }
    }
    return false;
}

static bool dma_access_allowed(TC4xDmaState *s, hwaddr off,
                                MemTxAttrs attrs, bool write)
{
    unsigned channel;

    /* UM 9.3.8: the same limited register set is reachable while sleep is
     * requested and while DISS is asserted. The timestamp itself continues
     * running, but TIME is not accessible until the module is enabled. */
    if (dma_stop_requested(s) || (REG(s, 0) & 2)) {
        bool configuration = dma_prot_register(s, off) ||
            (off >= 0x1000 && off < 0x1000 + s->channels / 8 * 0x80 &&
             (off & 0x7f) < 0x18);

        if (!(configuration || off == 0 || off == 4 || off == 8 || off == 0x8c)) {
            return false;
        }
    }
    /* Table 644: OEN is the read condition, writes always signal BE.
     * The disabled-module restrictions above also apply to OCDS reads. */
    if (dma_me_register(off)) {
        return s->me_ocds_enabled && !write;
    }
    if (off >= 0x1000 && off < 0x1000 + s->channels / 8 * 0x80) {
        unsigned sub = off & 0x7f, rp = (off - 0x1000) / 0x80;

        if (sub >= 0x38 && sub <= 0x4c) {
            return !(write && (attrs.user || sub == 0x48)) &&
                   tricore_apu_allowed(&RP(s, rp, 0), attrs, write);
        }
    }
    if (off >= 0x1e00 && off < 0x1e00 + s->channels * 4) {
        channel = (off - 0x1e00) / 4;
    } else if (off >= 0x2000 && off < 0x2000 + s->channels * 0x20) {
        channel = (off - 0x2000) / 0x20;
    } else {
        return true;
    }
    return !(write && attrs.user) && dma_channel_assigned(s, channel) &&
           tricore_apu_allowed(&RP(s, HRR(s, channel) & 15, 0), attrs, write);
}

/* TC4Dx UM Table 639: selection depends on the old assignment as well as
 * the new attributes. In particular, a non-CS owner cannot manufacture a
 * secure DMA initiator by setting MODE.CS. */
static bool dma_mode_allowed(TC4xDmaState *s, hwaddr off, uint32_t value,
                             MemTxAttrs attrs)
{
    uint32_t old = REG(s, off), cse = REG(s, 0x28);
    bool cs = value & 2;
    bool match = extract32(value, 24, 3) == extract32(cse, 8, 3);

    if (!(cse & (1U << 11))) {
        return !cs && tricore_prot_unlocked(REG(s, 0x24), attrs);
    }
    if (!(old & (1U << 31))) {
        return cs == match &&
               tricore_prot_unlocked(REG(s, cs ? 0x28 : 0x24), attrs);
    }
    if (!(old & 2)) {
        return !cs && !match &&
               tricore_prot_unlocked(REG(s, 0x24), attrs);
    }
    return (!(value & (1U << 31)) || (cs && match)) &&
           tricore_prot_unlocked(cse, attrs);
}

static MemTxResult dma_read_locked(void *opaque, hwaddr offset, uint64_t *value,
                           unsigned size, MemTxAttrs attrs)
{
    TC4xDmaState *s = opaque;
    hwaddr off = offset & ~3ULL;

    dma_sync(s);
    if (!dma_access_allowed(s, off, attrs, false)) {
        return MEMTX_ERROR;
    }
    /* Table 644 marks TIME, MODE and HRR as word-only on writes, not reads.
     * DMA PROT registers have no width restriction (UM 3.1.2.2.3, p. 70). */
    if (off == 0x80) {
        dma_time_sync(s);
    }

    if (!dma_me_register(off)) {
        dma_reg_mask(s, off);
    }
    *value = (off == 8 ? DMA_ID : REG(s, off)) >> ((offset & 3) * 8);
    if (off == 0x90) {
        *value = 0; /* LCLTEST is a write-only command, never stored state. */
    }
    return MEMTX_OK;
}

static bool dma_write_prot(uint32_t *reg, uint32_t value, MemTxAttrs attrs,
                           bool cse)
{
    uint32_t old = *reg, next = old & ~0xf00U;
    bool owner = tricore_prot_unlocked(old & ~7U, attrs);
    bool config = (old & 7) <= 2 ||
                  ((value & 8) && ((value & 7) == 1 || (value & 7) == 2));

    if (!tricore_prot_write(&next, value, attrs)) {
        return false;
    }
    /* Table 647 also permits CSEN/CSTAGOFF on a valid transition into
     * Config/ConfigSec. Check the original owner, before OWEN changes it. */
    if (cse) {
        next |= (owner && config ? value : old) & 0xf00;
    }
    *reg = next;
    return true;
}

/* Isolated default-off optimization of quiescent TCS configuration writes.
 * Requests, control writes, active transfers and side-effect branches retain
 * the original path. No cached eligibility or migration fields are added. */
static bool dma_quiet_config, dma_quiet_verify;
static uint64_t dma_quiet_skipped, dma_quiet_checked;

static void dma_quiet_dump(void)
{
    fprintf(stderr, "DMAQUIET skipped=%"PRIu64" checked=%"PRIu64"\n",
            dma_quiet_skipped, dma_quiet_checked);
}
static void __attribute__((constructor)) dma_quiet_init(void)
{
    dma_quiet_config = getenv("TC4X_DMA_QUIET_CONFIG") != NULL;
    dma_quiet_verify = getenv("TC4X_DMA_QUIET_VERIFY") != NULL;
    if (dma_quiet_config) {
        atexit(dma_quiet_dump);
    }
}

static bool dma_quiet_configuration(TC4xDmaState *s)
{
    return !s->dispatching && !s->syncing &&
           s->me_channel[0] == DMA_ME_IDLE &&
           s->me_channel[1] == DMA_ME_IDLE &&
           !s->phase_active[0] && !s->phase_active[1] &&
           !s->phase_active[2] && s->control_deadline < 0 &&
           !s->icu_pending && !s->channel_suspend_request &&
           !timer_pending(s->timer) && !dma_stop_requested(s) &&
           !(REG(s, 0) & 2) && clock_get(s->fclock);
}

static void dma_quiet_reference_check(TC4xDmaState *s)
{
    uint32_t registers[ARRAY_SIZE(s->regs)];
    bool pending[ARRAY_SIZE(s->pending)];
    int64_t deadlines[2];
    /* A TCS data write changes neither pending/TSR eligibility nor ICU/reset
     * controls. If idle scheduling had work, the skip predicate is unsound. */
    assert(dma_next_channel_reference(s) == -1);
    assert(!dma_control_pending_reference(s));
    memcpy(registers, s->regs, sizeof(registers));
    memcpy(pending, s->pending, sizeof(pending));
    memcpy(deadlines, s->me_deadline, sizeof(deadlines));
    dma_schedule(s);
    assert(dma_quiet_configuration(s));
    assert(memcmp(registers, s->regs, sizeof(registers)) == 0);
    assert(memcmp(pending, s->pending, sizeof(pending)) == 0);
    assert(memcmp(deadlines, s->me_deadline, sizeof(deadlines)) == 0);
    dma_quiet_checked++;
}

static MemTxResult dma_write_locked(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    TC4xDmaState *s = opaque;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;
    hwaddr off = offset & ~3ULL;
    uint32_t mask = dma_reg_mask(s, off) & lanes;
    bool quiet_tcs_write = false;

    if ((off >= 0x22c0 && off < 0x22e0) || off == 0x1e58) {
        dma_diag_record(s, 22, "reg-write", off, value);
    }
    dma_sync(s);
    if (!dma_access_allowed(s, off, attrs, true)) {
        return MEMTX_ERROR;
    }
    if (off >= 0x1800 && off < 0x1800 + s->channels * 4) {
        if (size != 4 || (offset & 3) || attrs.user ||
            !dma_hrr_allowed(s, (off - 0x1800) / 4, value, attrs)) {
            return MEMTX_ERROR;
        }
    }
    if (off >= 0x1a00 && off < 0x1a00 + s->channels * 4) {
        unsigned c = (off - 0x1a00) / 4;

        if (attrs.user || !dma_channel_assigned(s, c) ||
            !tricore_prot_unlocked(RP(s, HRR(s, c) & 15, 0x20), attrs)) {
            return MEMTX_ERROR;
        }
    }
    if (off == 8 || off == 0x84 ||
        (off >= 0x1c00 && off < 0x1c00 + s->channels * 4)) {
        return MEMTX_ERROR;
    }
    if (dma_prot_register(s, off)) {
        uint32_t merged = (REG(s, off) & ~lanes) | ((value << shift) & lanes);

        /* Preserve untouched byte lanes, including CSE-specific control
         * bits. Stored PROT values never retain the OWEN/SWEN strobes. */
        if (attrs.user ||
            !dma_write_prot(&REG(s, off), merged, attrs, off == 0x28)) {
            return MEMTX_ERROR;
        }
        return MEMTX_OK;
    }
    if (off >= 0x1000 && off < 0x1000 + s->channels / 8 * 0x80) {
        unsigned sub = off & 0x7f;

        if (sub == 0x30 && (size != 4 || (offset & 3) || attrs.user ||
                           !dma_mode_allowed(s, off, value, attrs))) {
            return MEMTX_ERROR;
        }
        if (sub < 0x18 && (attrs.user ||
            !tricore_prot_unlocked(REG(s, (off & ~0x7fULL) + 0x20), attrs))) {
            return MEMTX_ERROR;
        }
    }
    switch (off) {
    case 0: case 4: case 0x80: case 0x88: case 0x8c: case 0x90:
        if (attrs.user || !tricore_prot_unlocked(REG(s, 0x24), attrs) ||
            (off == 0x80 && (size != 4 || (offset & 3)))) {
            return MEMTX_ERROR;
        }
        break;
    }
    value <<= shift;
    if (off >= 0x2000 && off < 0x2000 + s->channels * 0x20) {
        unsigned c = (off - 0x2000) / 0x20;
        unsigned sub = off & 0x1f;
        unsigned shadow = (CH(s, c, 0x10) >> 16) & 0xf;
        bool shadow_readonly = shadow == 1 || shadow == 2;
        bool double_buffer = dma_double_buffered(CH(s, c, 0x10));

        if ((off & 0x1f) == 0x1c) {
            uint32_t *csr = &CH(s, c, 0x1c);
            /* FROZEN is hardware-set and software-clear only. */
            *csr &= ~(mask & ~value);
            if (value & (1U << 25)) {
                *csr &= ~0x30000U;
            }
            if (value & (1U << 26)) {
                *csr &= ~(ICH | (1U << 19));
                s->channel_irq[c] = false;
            }
            if (value & (1U << 27)) {
                dma_raise_irq(s, c);
            }
            if (value & (1U << 24)) {
                if (double_buffer) {
                    if (s->pending[c]) {
                        s->switch_pending[c] = true;
                    } else {
                        dma_switch_buffer(s, c);
                    }
                } else {
                    qemu_log_mask(LOG_GUEST_ERROR,
                                  "tc4x-dma: SWB without double buffering\n");
                }
            }
            if (value & (1U << 31)) {
                dma_request(s, c);
            }
        } else if (REG(s, 0x1c00 + c * 4) &&
                   !(sub == 0x18 && shadow_readonly)) {
            /* UM 9.5.1 allows TCS edits in suspend state. Pending requests
             * and TCOUNT survive; the resumed transfer uses these values. */
            REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
        } else if (sub == 0x18 && shadow_readonly) {
            /* The bad register write is discarded; an active move continues. */
            dma_record_error(s, c, 1U << 19);
        } else if (double_buffer &&
                   (sub == 0x18 || sub == (shadow < 10 ? 8 : 0xc)) &&
                   sub != dma_address_register(s, c, shadow >= 10)) {
            /* Only the dormant buffer pointer may change during a transfer. */
            REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
        } else if (double_buffer && (CH(s, c, 0x1c) & 0x3fff)) {
            /* Table 638 permits RDCRC reinitialization, not active pointers. */
            if (sub == 0) {
                REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
            }
        } else if (shadow_readonly && sub == (shadow == 1 ? 8 : 0xc) &&
                   (CH(s, c, 0x1c) & 0x3fff)) {
            CH(s, c, 0x18) = (CH(s, c, 0x18) & ~mask) | (value & mask);
        } else if (sub == 0x18 && (shadow == 5 || shadow == 6)) {
            CH(s, c, 0x18) = (CH(s, c, 0x18) & ~mask) | (value & mask);
        } else if (sub == 0x14 && s->pending[c]) {
            /* TREL may be changed for the next transaction, not this TCOUNT. */
            mask &= 0x3fff;
            CH(s, c, 0x14) = (CH(s, c, 0x14) & ~mask) | (value & mask);
        } else if (!s->pending[c] && !(TSR(s, c) & 1)) {
            REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
            quiet_tcs_write = dma_quiet_config && !dma_channel_active(s, c);
        }
    } else if (off >= 0x1e00 && off < 0x1e00 + s->channels * 4) {
        unsigned c = (off - 0x1e00) / 4;
        uint32_t *tsr = &TSR(s, c);
        *tsr = (*tsr & ~mask) | (value & mask);
        if (value & 1) {
            *tsr |= 1;
        }
        if (value & (1U << 16)) {
            *tsr |= 2;
        }
        if (value & (1U << 17)) {
            *tsr &= ~2U;
        }
        if (value & (1U << 18)) {
            *tsr &= ~4U;
        }
        if (value & (1U << 8)) {
            *tsr |= dma_channel_active(s, c) ? 0x100 : 0x300;
        }
        if (value & (1U << 24)) {
            *tsr &= ~0x300U;
        }
    } else if (off >= 0x1000 && off < 0x1000 + s->channels / 8 * 0x80) {
        unsigned p = (off - 0x1000) / 0x80;
        switch (off & 0x7f) {
        case 0x30:
            REG(s, off) = ((REG(s, off) & ~mask) | (value & mask)) & 0x87ff0003;
            break;
        case 0x40:
            if (value & 1) {
                qemu_irq_pulse(s->irq[128 + p]);
            }
            break;
        case 0x4c:
            RP(s, p, 0x48) &= ~(value & 0xff0f0000);
            s->trl_irq[p] &= ~(value & 0xf8000000);
            break;
        default:
            REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
            break;
        }
    } else {
        switch (off) {
        case 0x80:
            dma_time_sync(s);
            REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
            s->time_fraction = 0;
            break;
        case 0x8c:
            if (value & (1U << 28)) {
                dma_time_sync(s);
                REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
                dma_time_suspend_update(s);
            }
            break;
        case 0:
            REG(s, 0) = (REG(s, 0) & ~mask) | (value & mask);
            if (!dma_stop_requested(s)) {
                REG(s, 0) &= ~2U;
            }
            break;
        case 4:
            if (value & 0x8000) {
                REG(s, 4) = (REG(s, 4) & ~mask) | (value & mask);
            }
            break;
        case 0x88:
            REG(s, 0x84) &= ~(value & 0x50000);
            break;
        case 0x90:
            /* UM 9.4.12: each LCLT write injects one comparator fault.
             * This functional pulse is latched/reacted to by the SMU;
             * it is not a DMA transfer error or a held alarm source. */
            if (value & 1) {
                qemu_irq_pulse(s->lockstep_alarm);
            }
            break;
        default:
            REG(s, off) = (REG(s, off) & ~mask) | (value & mask);
            break;
        }
    }
    dma_update_irqs(s);
    if (quiet_tcs_write && dma_quiet_configuration(s)) {
        if (dma_quiet_verify) {
            dma_quiet_reference_check(s);
        } else {
            dma_quiet_skipped++;
        }
    } else {
        dma_schedule(s);
    }
    /* Preserve both access-time synchronization points and every due event. */
    dma_sync(s);
    return MEMTX_OK;
}

static void dma_channel_suspend_input(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    s->channel_suspend_request = !!level;
    dma_schedule(s);
}

static void dma_hw_request(void *opaque, int channel, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;
    if (level) {
        dma_external_request(s, channel);
        dma_update_irqs(s);
    }
}

static void dma_icu_request(void *opaque, int index, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    s->icu_pending = level;
    dma_schedule(s);
    if (level && s->ir) {
        unsigned c = FIELD_EX32(s->ir->lwsr[s->tos], LWSR, PN);
        dma_diag_record(s, c, "icu-input", 0, s->ir->lwsr[s->tos]);
    }
}

static void dma_sleep_input(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    s->sleep_request = !!level;
    dma_schedule(s);
}

static void dma_shutdown_input(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    s->shutdown_request = !!level;
    dma_schedule(s);
}

static void dma_clock_changed(void *opaque, ClockEvent event)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    s->local_clock_changing = event == ClockPreUpdate;
    if (event == ClockPreUpdate) {
        dma_sync(s);
        for (unsigned n = 0; n < 3; n++) {
            dma_phase_sync(s, n);
        }
        timer_del(s->timer);
        return;
    }
    for (unsigned me = 0; me < 2; me++) {
        s->me_deadline[me] = -1;
    }
    s->control_deadline = -1;
    dma_schedule(s);
}

static void dma_time_clock_changed(void *opaque, ClockEvent event)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    if (event == ClockPreUpdate) {
        dma_time_sync(s);
    } else {
        s->time_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
}

static void dma_reset(DeviceState *dev)
{
    DMA_LOCAL_GUARD(TC4X_DMA(dev));
    TC4xDmaState *s = TC4X_DMA(dev);
    uint32_t time = 0, timeocs = 0, otss = 0;
    uint32_t susen[128] = { 0 };

    if (s->application_reset) {
        /* TIME is System-domain, independently of the Application-domain
         * channel state. Preserve its sub-tick phase as well as its count. */
        dma_time_sync(s);
        time = REG(s, 0x80);
    } else {
        s->time_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->time_fraction = 0;
    }
    /* UM Table 644 and SMM 37.3.4: Debug-domain state survives both warm
     * reset types only when OCDS was enabled at the reset request. TIME
     * belongs to the System domain and is handled independently above. */
    if (s->debug_retention) {
        timeocs = REG(s, 0x8c);
        otss = REG(s, 4);
        for (unsigned c = 0; c < s->channels; c++) {
            susen[c] = REG(s, 0x1a00 + c * 4);
        }
    }
    for (unsigned n = 0; n < 3; n++) {
        dma_phase_clear(s, n);
    }
    s->phases_loaded = false;
    timer_del(s->timer);
    memset(s->regs, 0, sizeof(s->regs));
    REG(s, 0x80) = time;
    REG(s, 0x8c) = timeocs;
    REG(s, 4) = otss;
    for (unsigned c = 0; c < s->channels; c++) {
        REG(s, 0x1a00 + c * 4) = susen[c];
    }
    dma_time_suspend_update(s);
    memset(s->pending, 0, sizeof(s->pending));
    memset(s->channel_irq, 0, sizeof(s->channel_irq));
    memset(s->switch_pending, 0, sizeof(s->switch_pending));
    memset(s->buffer_full, 0, sizeof(s->buffer_full));
    memset(s->trl_irq, 0, sizeof(s->trl_irq));
    s->icu_pending = false;
    s->dispatching = false;
    s->engines_loaded = false;
    s->control_deadline = -1;
    for (unsigned me = 0; me < 2; me++) {
        s->me_channel[me] = DMA_ME_IDLE;
        s->me_deadline[me] = -1;
    }
    REG(s, 0) = 3;
    REG(s, 0x28) = 0x4c000000; /* CPUcs TAG12 owns PROTCSE after reset. */
    for (unsigned p = 0; p < s->channels / 8; p++) {
        RP(s, p, 0) = 0x10000003;
        RP(s, p, 8) = UINT32_MAX;
        RP(s, p, 0xc) = 0xff;
        RP(s, p, 0x10) = 0x00ff00ff;
        RP(s, p, 0x14) = 0x00ff00ff;
        RP(s, p, 0x30) = 1;
        RP(s, p, 0x44) = 0x24030000;
    }
    dma_channel_suspend_update(s);
    dma_update_irqs(s);
}

/* Late helpers follow the canonical read/write implementations. */
static void dma_local_refresh(TC4xDmaState *s)
{
    s->local_ready = !s->local_clock_changing && dma_quiet_configuration(s) &&
        !memchr(s->pending, 1, sizeof(s->pending)) &&
        !memchr(s->irq_level, 1, sizeof(s->irq_level)) &&
        !dma_control_pending_reference(s);
}

static bool dma_local_read_offset(TC4xDmaState *s, hwaddr off, unsigned size)
{
    return size == 4 && !(off & 3) &&
           ((off >= 0x1e00 && off < 0x1e00 + s->channels * 4) ||
            (off >= 0x2000 && off < 0x2000 + s->channels * 0x20));
}

static bool dma_local_write_offset(TC4xDmaState *s, hwaddr off, unsigned size)
{
    unsigned c, sub, shadow;
    if (size != 4 || (off & 3) || off < 0x2000 ||
        off >= 0x2000 + s->channels * 0x20 || (off & 0x1f) > 0x14) {
        return false;
    }
    c = (off - 0x2000) / 0x20;
    sub = off & 0x1f;
    shadow = (CH(s, c, 0x10) >> 16) & 15;
    /* Only the canonical ordinary idle register-assignment branch. */
    return !s->pending[c] && !(TSR(s, c) & 1) &&
           !REG(s, 0x1c00 + c * 4) &&
           !dma_double_buffered(CH(s, c, 0x10)) &&
           !((shadow == 1 || shadow == 2) &&
             sub == (shadow == 1 ? 8 : 0xc) && (CH(s, c, 0x1c) & 0x3fff));
}

/* Compare every device field after the mutex/derived-state fields. This
 * includes the entire register bank, pending/IRQ state, deadlines and phases.
 * Canonical code executes once; fast write's expected delta is not applied. */
static MemTxResult dma_local_reference(TC4xDmaState *s, hwaddr off,
                                      uint64_t *value, unsigned size,
                                      MemTxAttrs attrs, bool write)
{
    enum { start = offsetof(TC4xDmaState, fclock) };
    uint8_t expected[sizeof(*s) - start];
    uint64_t predicted = REG(s, off);
    bool allowed = dma_access_allowed(s, off, attrs, write);
    MemTxResult result;

    assert(bql_locked() && s->local_ready && !s->local_clock_changing);
    assert(dma_quiet_configuration(s));
    memcpy(expected, (uint8_t *)s + start, sizeof(expected));
    if (write && allowed) {
        uint32_t mask = dma_reg_mask(s, off);
        uint32_t word = (REG(s, off) & ~mask) | (*value & mask);
        memcpy(expected + offsetof(TC4xDmaState, regs) - start + off,
               &word, sizeof(word));
    }
    result = write ? dma_write_locked(s, off, *value, size, attrs) :
                     dma_read_locked(s, off, value, size, attrs);
    assert(result == (allowed ? MEMTX_OK : MEMTX_ERROR));
    if (allowed && !write) {
        assert(*value == predicted);
    }
    /* The unoptimized scheduler refreshes the epoch of an inactive phase.
     * It has no deadline or fractional progress and is reset again on start.
     * Compare all live timing state; normalize only these inert epochs. */
    for (unsigned n = 0; n < 3; n++) {
        assert(!s->phase_active[n] && !s->phase_remaining[n] &&
               !s->phase_fraction[n] && !s->phase_period[n]);
        memcpy(expected + offsetof(TC4xDmaState, phase_epoch) - start +
               n * sizeof(s->phase_epoch[0]), &s->phase_epoch[n],
               sizeof(s->phase_epoch[0]));
    }
    assert(!memcmp(expected, (uint8_t *)s + start, sizeof(expected)));
    assert(!timer_pending(s->timer));
    return result;
}

static MemTxResult dma_local_access(TC4xDmaState *s, hwaddr off,
                                   uint64_t *value, unsigned size,
                                   MemTxAttrs attrs, bool write)
{
    bool allowed = dma_access_allowed(s, off, attrs, write);
    if (!allowed) {
        return MEMTX_ERROR;
    }
    if (write) {
        uint32_t mask = dma_reg_mask(s, off);
        REG(s, off) = (REG(s, off) & ~mask) | (*value & mask);
    } else {
        *value = REG(s, off);
    }
    return MEMTX_OK;
}

static MemTxResult dma_local_dispatch(void *opaque, hwaddr off, uint64_t *value,
                                     unsigned size, MemTxAttrs attrs, bool write)
{
    TC4xDmaState *s = opaque;
    unsigned c = current_cpu ? current_cpu->cpu_index : 8;
    bool candidate = dma_local_io && c < 8 && !bql_locked() &&
                     !attrs.unspecified && !attrs.debug;
    MemTxResult result;

    if (candidate && !dma_local_verify) {
        QEMU_LOCK_GUARD(&s->local_mutex);
        if (s->local_ready &&
            (write ? dma_local_write_offset(s, off, size) :
                     dma_local_read_offset(s, off, size))) {
            result = dma_local_access(s, off, value, size, attrs, write);
            (write ? dma_local_writes : dma_local_reads)[c]++;
            return result;
        }
    }
    /* Local lock scope has ended; slow entries always acquire BQL first. */
    BQL_LOCK_GUARD();
    DMA_LOCAL_GUARD(s);
    if (candidate && dma_local_verify && s->local_depth == 1 &&
        s->local_ready && (write ? dma_local_write_offset(s, off, size) :
                                  dma_local_read_offset(s, off, size))) {
        result = dma_local_reference(s, off, value, size, attrs, write);
        (write ? dma_local_writes : dma_local_reads)[c]++;
        dma_local_verified[c]++;
        return result;
    }
    if (candidate) {
        dma_local_fallback[c]++;
    }
    return write ? dma_write_locked(s, off, *value, size, attrs) :
                   dma_read_locked(s, off, value, size, attrs);
}

static MemTxResult dma_read(void *opaque, hwaddr off, uint64_t *value,
                           unsigned size, MemTxAttrs attrs)
{
    return dma_local_dispatch(opaque, off, value, size, attrs, false);
}

static MemTxResult dma_write(void *opaque, hwaddr off, uint64_t value,
                            unsigned size, MemTxAttrs attrs)
{
    return dma_local_dispatch(opaque, off, &value, size, attrs, true);
}

static const MemoryRegionOps dma_ops = {
    .read_with_attrs = dma_read, .write_with_attrs = dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void dma_application_reset(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4X_DMA(opaque)->application_reset = !!level;
}

static void dma_debug_retention(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4X_DMA(opaque)->debug_retention = !!level;
}

static void dma_init_done(void *opaque, int n, int level)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = TC4X_DMA(opaque);
    uint32_t *prot[] = { &REG(s, 0x24) };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void dma_init(Object *obj)
{
    TC4xDmaState *s = TC4X_DMA(obj);

    qemu_rec_mutex_init(&s->local_mutex);

    s->control_deadline = -1;
    for (unsigned me = 0; me < 2; me++) {
        s->me_channel[me] = DMA_ME_IDLE;
        s->me_deadline[me] = -1;
    }
    qdev_init_gpio_in_named(DEVICE(obj), dma_init_done,
                            "init-done", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_application_reset,
                           "application-reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_debug_retention,
                           "debug-retention", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_channel_suspend_input,
                           "channel-suspend", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->suspend_ack, "suspend-ack", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_me_ocds_input,
                           "me-ocds-enable", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_time_ocds_input,
                           "time-ocds-enable", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_time_suspend_input,
                           "time-suspend", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_sleep_input, "sleep-request", 1);
    qdev_init_gpio_in_named(DEVICE(s), dma_shutdown_input, "shutdown-request", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->lockstep_alarm, "alarm", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dma_tick, s);
    s->fclock = qdev_init_clock_in(DEVICE(s), "fclock", dma_clock_changed,
                                  s, ClockPreUpdate | ClockUpdate);
    s->fstm = qdev_init_clock_in(DEVICE(s), "fstm", dma_time_clock_changed,
                               s, ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &dma_ops, s, TYPE_TC4X_DMA, 0x4000);
    if (dma_local_io) {
        memory_region_enable_lockless_io(&s->mmio);
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned i = 0; i < ARRAY_SIZE(s->irq); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
}

static void dma_realize(DeviceState *dev, Error **errp)
{
    TC4xDmaState *s = TC4X_DMA(dev);
    if (s->channels != 64 && s->channels != 128) {
        error_setg(errp, "TC4Z DMA supports 64 or 128 channels");
        return;
    }
    if (s->tag_base != 16 && s->tag_base != 32) {
        error_setg(errp, "TC4Z DMA TAG pool must start at 16 or 32");
        return;
    }
    if (s->ir && s->tos >= s->ir->num_isps) {
        error_setg(errp, "DMA service provider index is outside the IR");
        return;
    }
    qdev_init_gpio_in_named(dev, dma_hw_request, "request", s->channels);
    qdev_init_gpio_in_named(dev, dma_icu_request, "icu", 1);
    tc4x_peripheral_sync_register(s, dma_sync_device);
}

static void dma_finalize(Object *obj)
{
    TC4xDmaState *s = TC4X_DMA(obj);

    tc4x_peripheral_sync_unregister(s);
    timer_free(s->timer);
    qemu_rec_mutex_destroy(&s->local_mutex);
}

static int dma_phase_pre_save(void *opaque)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;

    for (unsigned n = 0; n < 3; n++) {
        dma_phase_sync(s, n);
    }
    return 0;
}

static int dma_phase_restore(TC4xDmaState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned n = 0; n < 3; n++) {
        bool active = n < 2 ? s->me_channel[n] != DMA_ME_IDLE : dma_control_pending(s);
        int64_t deadline = n < 2 ? s->me_deadline[n] : s->control_deadline;

        if (!s->phases_loaded) {
            dma_phase_clear(s, n);
            if (active) {
                dma_phase_start(s, n);
                if (deadline >= 0 && s->phase_period[n]) {
                    uint64_t ns = MAX(deadline - now, 0);
                    uint64_t lo = ns << 32, hi = ns >> 32, fraction;

                    if (hi >= s->phase_period[n]) {
                        return -EINVAL;
                    }
                    fraction = divu128(&lo, &hi, s->phase_period[n]);
                    s->phase_remaining[n] = lo + !!fraction;
                    s->phase_fraction[n] = fraction ? s->phase_period[n] - fraction : 0;
                    if (s->phase_remaining[n] > 8) {
                        /* A legacy nanosecond deadline rounded an eight-cycle
                         * interval upwards. Do not infer a ninth cycle. */
                        if (ns > clock_ticks_to_ns(s->fclock, 8) + 1) {
                            return -EINVAL;
                        }
                        s->phase_remaining[n] = 8;
                        s->phase_fraction[n] = 0;
                    }
                }
                /* Gated old streams lost progress before saving. Keep their
                 * known behavior (one full interval) instead of inventing it. */
            }
        }
        if ((s->phase_active[n] && !active) ||
            (s->phases_loaded && n < 2 && active && !s->phase_active[n]) ||
            (!s->phase_active[n] &&
             (s->phase_remaining[n] || s->phase_fraction[n] || s->phase_period[n]))) {
            return -EINVAL;
        }
        if (s->phase_remaining[n] > 8 || s->phase_epoch[n] < 0 ||
            s->phase_epoch[n] > now ||
            (s->phase_period[n] && s->phase_fraction[n] >= s->phase_period[n]) ||
            (!s->phase_period[n] && s->phase_fraction[n]) ||
            (!s->phase_remaining[n] && s->phase_fraction[n])) {
            return -EINVAL;
        }
    }
    return 0;
}

static int dma_post_load(void *opaque, int version_id)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = opaque;
    if (version_id < 5) {
        memset(s->switch_pending, 0, sizeof(s->switch_pending));
        memset(s->buffer_full, 0, sizeof(s->buffer_full));
    }
    if (version_id < 4) {
        s->time_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->time_fraction = 0;
    }
    if (s->time_epoch < 0) {
        return -EINVAL;
    }
    if (!s->engines_loaded && timer_pending(s->timer) &&
        !dma_stop_requested(s) && !(REG(s, 0) & 2) && clock_get(s->fclock)) {
        /* Old streams chose both channels at the timer boundary. Preserve
         * that boundary when reconstructing their outstanding transfers. */
        int64_t deadline = timer_expire_time_ns(s->timer);

        for (unsigned me = 2; me--;) {
            int c = dma_next_channel(s);

            if (c >= 0) {
                s->me_channel[me] = c;
                s->me_deadline[me] = deadline;
            }
        }
        if (dma_control_pending(s)) {
            s->control_deadline = deadline;
        }
    }
    for (unsigned me = 0; me < 2; me++) {
        unsigned c = s->me_channel[me];

        if (s->me_deadline[me] < -1 ||
            (c == DMA_ME_IDLE && s->me_deadline[me] != -1) ||
            (c != DMA_ME_IDLE && (c >= s->channels || (REG(s, 0) & 2)))) {
            return -EINVAL;
        }
    }
    if (s->control_deadline < -1 ||
        (s->me_channel[0] != DMA_ME_IDLE &&
         s->me_channel[0] == s->me_channel[1])) {
        return -EINVAL;
    }
    if (dma_phase_restore(s)) {
        return -EINVAL;
    }
    for (unsigned me = 0; me < 2; me++) {
        if (!s->me_debug_loaded) {
            ME_SR(s, me) = 0;
            for (unsigned i = 0; i < 8; i++) {
                ME_TCS(s, me, i * 4) = 0;
            }
            if (s->me_channel[me] != DMA_ME_IDLE) {
                dma_me_capture(s, me, s->me_channel[me]);
            }
        }
        /* A migration cannot occur in the middle of a synchronous access. */
        if ((ME_SR(s, me) & ~0x007f0000U) ||
            (ME_TCS(s, me, 0x10) & ~0xff7fffffU) ||
            (ME_TCS(s, me, 0x14) & ~0x1fff3fffU) ||
            (ME_TCS(s, me, 0x1c) & ~0x00cfbfffU) ||
            (s->me_channel[me] != DMA_ME_IDLE &&
             ME_SR(s, me) != (uint32_t)s->me_channel[me] << 16)) {
            return -EINVAL;
        }
    }
    dma_time_suspend_update(s);
    /* Old streams retained event pins. The IR restores latched requests. */
    memset(s->channel_irq, 0, sizeof(s->channel_irq));
    memset(s->trl_irq, 0, sizeof(s->trl_irq));
    dma_update_irqs(s);
    for (unsigned i = 0; i < ARRAY_SIZE(s->irq); i++) {
        qemu_set_irq(s->irq[i], s->irq_level[i]);
    }
    dma_schedule(s);
    return 0;
}

static int dma_pre_load(void *opaque)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4xDmaState *s = TC4X_DMA(opaque);

    s->application_reset = false;
    s->debug_retention = false;
    s->me_ocds_enabled = s->me_debug_loaded = false;
    s->time_ocds_enabled = s->time_suspend_request = false;
    s->sleep_request = s->shutdown_request = false;
    s->channel_suspend_request = false;
    s->phases_loaded = false;
    for (unsigned n = 0; n < 3; n++) {
        dma_phase_clear(s, n);
    }
    s->dispatching = s->engines_loaded = false;
    s->control_deadline = -1;
    for (unsigned me = 0; me < 2; me++) {
        s->me_channel[me] = DMA_ME_IDLE;
        s->me_deadline[me] = -1;
    }
    return 0;
}

static bool dma_engines_needed(void *opaque)
{
    TC4xDmaState *s = opaque;

    return s->me_channel[0] != DMA_ME_IDLE ||
           s->me_channel[1] != DMA_ME_IDLE || s->control_deadline >= 0;
}

static int dma_engines_post_load(void *opaque, int version_id)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4X_DMA(opaque)->engines_loaded = true;
    return 0;
}

static const VMStateDescription vmstate_dma_engines = {
    .name = "tc4x-dma/move-engines", .version_id = 1, .minimum_version_id = 1,
    .needed = dma_engines_needed, .post_load = dma_engines_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(me_channel, TC4xDmaState, 2),
        VMSTATE_INT64_ARRAY(me_deadline, TC4xDmaState, 2),
        VMSTATE_INT64(control_deadline, TC4xDmaState),
        VMSTATE_END_OF_LIST()
    },
};

static bool dma_application_reset_needed(void *opaque)
{
    return TC4X_DMA(opaque)->application_reset;
}

static const VMStateDescription vmstate_dma_application_reset = {
    .name = "tc4x-dma/application-reset", .version_id = 1,
    .minimum_version_id = 1, .needed = dma_application_reset_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(application_reset, TC4xDmaState),
        VMSTATE_END_OF_LIST()
    },
};

static bool dma_time_ocds_needed(void *opaque)
{
    TC4xDmaState *s = opaque;
    return s->time_ocds_enabled || s->time_suspend_request;
}

static const VMStateDescription vmstate_dma_time_ocds = {
    .name = "tc4x-dma/time-ocds", .version_id = 1, .minimum_version_id = 1,
    .needed = dma_time_ocds_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(time_ocds_enabled, TC4xDmaState),
        VMSTATE_BOOL(time_suspend_request, TC4xDmaState),
        VMSTATE_END_OF_LIST()
    },
};

static bool dma_power_inputs_needed(void *opaque)
{
    TC4xDmaState *s = opaque;

    return s->sleep_request || s->shutdown_request;
}

static const VMStateDescription vmstate_dma_power_inputs = {
    .name = "tc4x-dma/power-inputs", .version_id = 1, .minimum_version_id = 1,
    .needed = dma_power_inputs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(sleep_request, TC4xDmaState),
        VMSTATE_BOOL(shutdown_request, TC4xDmaState),
        VMSTATE_END_OF_LIST()
    },
};

static bool dma_channel_suspend_needed(void *opaque)
{
    return TC4X_DMA(opaque)->channel_suspend_request;
}

static const VMStateDescription vmstate_dma_channel_suspend = {
    .name = "tc4x-dma/channel-suspend", .version_id = 1, .minimum_version_id = 1,
    .needed = dma_channel_suspend_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(channel_suspend_request, TC4xDmaState),
        VMSTATE_END_OF_LIST()
    },
};

static bool dma_phase_needed(void *opaque)
{
    TC4xDmaState *s = opaque;

    return s->phase_active[0] || s->phase_active[1] || s->phase_active[2];
}

static int dma_phase_loaded(void *opaque, int version_id)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4X_DMA(opaque)->phases_loaded = true;
    return 0;
}

static const VMStateDescription vmstate_dma_phase = {
    .name = "tc4x-dma/clock-progress", .version_id = 1, .minimum_version_id = 1,
    .needed = dma_phase_needed, .post_load = dma_phase_loaded,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL_ARRAY(phase_active, TC4xDmaState, 3),
        VMSTATE_UINT64_ARRAY(phase_remaining, TC4xDmaState, 3),
        VMSTATE_UINT64_ARRAY(phase_fraction, TC4xDmaState, 3),
        VMSTATE_UINT64_ARRAY(phase_period, TC4xDmaState, 3),
        VMSTATE_INT64_ARRAY(phase_epoch, TC4xDmaState, 3),
        VMSTATE_END_OF_LIST()
    },
};

static bool dma_me_debug_needed(void *opaque)
{
    TC4xDmaState *s = opaque;

    if (s->me_ocds_enabled) {
        return true;
    }
    for (unsigned me = 0; me < 2; me++) {
        if (ME_SR(s, me)) {
            return true;
        }
        for (unsigned i = 0; i < 8; i++) {
            if (ME_TCS(s, me, i * 4)) {
                return true;
            }
        }
    }
    return false;
}

static int dma_me_debug_loaded(void *opaque, int version_id)
{
    DMA_LOCAL_GUARD(TC4X_DMA(opaque));
    TC4X_DMA(opaque)->me_debug_loaded = true;
    return 0;
}

static const VMStateDescription vmstate_dma_me_debug = {
    .name = "tc4x-dma/me-debug", .version_id = 1, .minimum_version_id = 1,
    .needed = dma_me_debug_needed, .post_load = dma_me_debug_loaded,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(me_ocds_enabled, TC4xDmaState),
        VMSTATE_END_OF_LIST()
    }
};

static bool dma_debug_retention_needed(void *opaque)
{
    return TC4X_DMA(opaque)->debug_retention;
}

static const VMStateDescription vmstate_dma_debug_retention = {
    .name = "tc4x-dma/debug-retention", .version_id = 1, .minimum_version_id = 1,
    .needed = dma_debug_retention_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(debug_retention, TC4xDmaState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_dma = {
    .name = TYPE_TC4X_DMA, .version_id = 6, .minimum_version_id = 1,
    .pre_load = dma_pre_load,
    .pre_save = dma_phase_pre_save, .post_load = dma_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fclock, TC4xDmaState),
        VMSTATE_TIMER_PTR(timer, TC4xDmaState),
        VMSTATE_UINT32_ARRAY(regs, TC4xDmaState, 0x4000 / 4),
        VMSTATE_BOOL_ARRAY(pending, TC4xDmaState, 128),
        VMSTATE_BOOL_ARRAY(irq_level, TC4xDmaState, 145),
        VMSTATE_BOOL_ARRAY_V(channel_irq, TC4xDmaState, 128, 2),
        VMSTATE_BOOL_V(icu_pending, TC4xDmaState, 3),
        VMSTATE_UINT32_ARRAY_V(trl_irq, TC4xDmaState, 16, 3),
        VMSTATE_CLOCK_V(fstm, TC4xDmaState, 4),
        VMSTATE_INT64_V(time_epoch, TC4xDmaState, 4),
        VMSTATE_UINT64_V(time_fraction, TC4xDmaState, 4),
        VMSTATE_BOOL_ARRAY_V(switch_pending, TC4xDmaState, 128, 5),
        VMSTATE_BOOL_ARRAY_V(buffer_full, TC4xDmaState, 128, 5),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_dma_debug_retention,
        &vmstate_dma_me_debug, &vmstate_dma_phase,
        &vmstate_dma_channel_suspend,
        &vmstate_dma_application_reset, &vmstate_dma_time_ocds,
        &vmstate_dma_engines, &vmstate_dma_power_inputs, NULL
    },
};

static const Property dma_properties[] = {
    DEFINE_PROP_UINT16("channels", TC4xDmaState, channels, 128),
    DEFINE_PROP_UINT8("tos", TC4xDmaState, tos, 7),
    DEFINE_PROP_UINT8("tag-base", TC4xDmaState, tag_base, 16),
    DEFINE_PROP_LINK("ir", TC4xDmaState, ir, TYPE_TC4X_IR, TC4xIRState *),
};

static void dma_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = dma_realize;
    device_class_set_props(dc, dma_properties);
    device_class_set_legacy_reset(dc, dma_reset);
    dc->vmsd = &vmstate_dma;
}

static const TypeInfo dma_info = {
    .name = TYPE_TC4X_DMA, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xDmaState), .instance_init = dma_init,
    .instance_finalize = dma_finalize, .class_init = dma_class_init,
};

static void dma_register_types(void)
{
    type_register_static(&dma_info);
}
type_init(dma_register_types)
