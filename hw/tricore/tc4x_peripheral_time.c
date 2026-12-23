/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "hw/tricore/tc4x_peripheral_time.h"
#include "cpu.h"

/* Device callbacks are serialized; TLS also prevents another vCPU from
 * observing a dispatcher's historical deadline as its own access time. */
static __thread int64_t peripheral_deadline = -1;

typedef struct TC4xPeripheralSyncEntry {
    void *opaque;
    TC4xPeripheralSync sync;
    int64_t deadline;
    int owner_cpu;
} TC4xPeripheralSyncEntry;

static TC4xPeripheralSyncEntry peripheral_syncs[64];
static unsigned peripheral_sync_limit;
static int64_t peripheral_sync_deadline[8] = { -1, -1, -1, -1,
                                               -1, -1, -1, -1 };
static int64_t peripheral_sync_any_deadline = -1;

static void peripheral_sync_recompute_deadline(void)
{
    int64_t any = -1;
    int64_t per_cpu[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };

    assert(bql_locked());
    for (unsigned i = 0; i < peripheral_sync_limit; i++) {
        int64_t deadline = peripheral_syncs[i].deadline;
        int owner = peripheral_syncs[i].owner_cpu;

        if (!peripheral_syncs[i].sync || deadline < 0) {
            continue;
        }
        if (owner < 0) {
            any = any < 0 ? deadline : MIN(any, deadline);
        } else if (owner < ARRAY_SIZE(per_cpu)) {
            per_cpu[owner] = per_cpu[owner] < 0 ?
                             deadline : MIN(per_cpu[owner], deadline);
        }
    }
    qatomic_set(&peripheral_sync_any_deadline, any);
    for (unsigned i = 0; i < ARRAY_SIZE(per_cpu); i++) {
        qatomic_set(&peripheral_sync_deadline[i], per_cpu[i]);
    }
}

int64_t tc4x_peripheral_time_ns(void)
{
    return peripheral_deadline >= 0 ? peripheral_deadline :
           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

int64_t tc4x_peripheral_time_enter(int64_t deadline)
{
    int64_t previous = peripheral_deadline;
    peripheral_deadline = deadline;
    return previous;
}

void tc4x_peripheral_time_leave(int64_t previous)
{
    peripheral_deadline = previous;
}

void tc4x_peripheral_sync_register(void *opaque, TC4xPeripheralSync sync)
{
    unsigned free = peripheral_sync_limit;

    assert(bql_locked());
    assert(opaque && sync);
    for (unsigned i = 0; i < peripheral_sync_limit; i++) {
        if (peripheral_syncs[i].opaque == opaque) {
            peripheral_syncs[i].sync = sync;
            return;
        }
        if (!peripheral_syncs[i].sync && free == peripheral_sync_limit) {
            free = i;
        }
    }
    assert(free < ARRAY_SIZE(peripheral_syncs));
    if (free == peripheral_sync_limit) {
        peripheral_sync_limit++;
    }
    peripheral_syncs[free] = (TC4xPeripheralSyncEntry) {
        .opaque = opaque,
        .sync = sync,
        .deadline = -1,
        .owner_cpu = -1,
    };
    peripheral_sync_recompute_deadline();
}

void tc4x_peripheral_sync_unregister(void *opaque)
{
    assert(bql_locked());
    for (unsigned i = 0; i < peripheral_sync_limit; i++) {
        if (peripheral_syncs[i].opaque == opaque) {
            peripheral_syncs[i] = (TC4xPeripheralSyncEntry) { 0 };
            while (peripheral_sync_limit &&
                   !peripheral_syncs[peripheral_sync_limit - 1].sync) {
                peripheral_sync_limit--;
            }
            peripheral_sync_recompute_deadline();
            return;
        }
    }
}

void tc4x_peripheral_sync_set_deadline(void *opaque, int64_t deadline)
{
    assert(bql_locked());
    for (unsigned i = 0; i < peripheral_sync_limit; i++) {
        if (peripheral_syncs[i].opaque == opaque) {
            peripheral_syncs[i].deadline = deadline;
            if (deadline >= 0) {
                peripheral_syncs[i].owner_cpu =
                    current_cpu && current_cpu->cpu_index < 8 ?
                    current_cpu->cpu_index : -1;
            }
            peripheral_sync_recompute_deadline();
            return;
        }
    }
    g_assert_not_reached();
}

bool tc4x_peripheral_sync_pending(unsigned cpu_index)
{
    int64_t any = qatomic_read(&peripheral_sync_any_deadline);
    int64_t owned = cpu_index < ARRAY_SIZE(peripheral_sync_deadline) ?
                    qatomic_read(&peripheral_sync_deadline[cpu_index]) : -1;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    return (any >= 0 && any <= now) || (owned >= 0 && owned <= now);
}

void tc4x_peripheral_sync_due(void)
{
    assert(bql_locked());
    /*
     * A second pass closes one same-time device cascade, for example
     * QSPI RX request -> DMA control phase, without advancing future work.
     */
    for (unsigned pass = 0; pass < 2; pass++) {
        for (unsigned i = 0; i < peripheral_sync_limit; i++) {
            TC4xPeripheralSync sync = peripheral_syncs[i].sync;

            if (sync) {
                sync(peripheral_syncs[i].opaque);
            }
        }
    }
    peripheral_sync_recompute_deadline();
}
