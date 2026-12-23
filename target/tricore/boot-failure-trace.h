/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TRICORE_BOOT_FAILURE_TRACE_H
#define TRICORE_BOOT_FAILURE_TRACE_H
void tricore_boot_failure_trace(CPUState *cs, const char *event,
                               uint32_t detail);
#endif
