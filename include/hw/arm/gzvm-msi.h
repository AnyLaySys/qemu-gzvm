/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_GZVM_MSI_H
#define HW_ARM_GZVM_MSI_H

/* SPI numbers here exclude the 32 SGIs and PPIs. */
static inline unsigned gzvm_msi_count(unsigned requested, unsigned base,
                                      unsigned next_spi)
{
    unsigned capacity = next_spi > base ? next_spi - base : 0;

    return requested < capacity ? requested : capacity;
}

static inline bool gzvm_msi_contains(int spi, unsigned base, unsigned count)
{
    return spi >= 0 && (unsigned)spi >= base && (unsigned)spi - base < count;
}
#endif
