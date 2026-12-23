/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_PERIPHERAL_TIME_H
#define HW_TRICORE_TC4X_PERIPHERAL_TIME_H

/* Planned event time for synchronous peripheral-to-peripheral cascades.
 * Each dispatcher restores its caller's context after a completed phase.
 * CPU accesses outside a cascade retain the ordinary virtual clock.
 */
int64_t tc4x_peripheral_time_ns(void);
int64_t tc4x_peripheral_time_enter(int64_t deadline);
void tc4x_peripheral_time_leave(int64_t previous);

typedef void (*TC4xPeripheralSync)(void *opaque);

/* Advance only deadline-driven peripheral work that can participate in a
 * CPU-visible polling loop. Registration and synchronization run under BQL. */
void tc4x_peripheral_sync_register(void *opaque, TC4xPeripheralSync sync);
void tc4x_peripheral_sync_unregister(void *opaque);
void tc4x_peripheral_sync_set_deadline(void *opaque, int64_t deadline);
bool tc4x_peripheral_sync_pending(unsigned cpu_index);
void tc4x_peripheral_sync_due(void);

#endif
