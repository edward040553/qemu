/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef TRICORE_FIELDS_H
#define TRICORE_FIELDS_H

/* PCXI and ICR field positions depend on the selected ISA revision. */
static inline uint32_t tricore_field_get(uint32_t reg, uint32_t mask)
{
    return (reg & mask) >> ctz32(mask);
}

static inline uint32_t tricore_field_set(uint32_t reg, uint32_t mask,
                                         uint32_t value)
{
    return (reg & ~mask) | ((value << ctz32(mask)) & mask);
}

#endif
