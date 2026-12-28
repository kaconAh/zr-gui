/* SPDX-License-Identifier: GPL-2.0-or-later
 * One row of an encoder source picture as planar samples. The format is a constant in every copy of
 * the loop, so the compiler can use vectors. tests/test_wave5_source.c compares every format.
 *
 * packing 0: 8 bit samples, 1: 10 bit in 16, 2: three 10 bit samples in 32. swapped: byte lanes
 * reversed within each 32 bit word (SRC_FORMAT endian 12). justified: value in the high bits. */
#ifndef NIKON_WAVE5_SOURCE_H
#define NIKON_WAVE5_SOURCE_H

static inline __attribute__((always_inline)) unsigned wl_wave5_sample(const uint8_t *row, unsigned x,
                                                                      unsigned packing, bool swapped, bool justified)
{
    if (!packing) { return row[swapped ? (x ^ 3u) : x]; }
    if (packing == 1) {
        unsigned v = swapped ? lduw_be_p(row + ((x * 2) ^ 2u)) : lduw_le_p(row + x * 2);
        return justified ? v >> 6 : v & 1023;
    }
    uint32_t word = swapped ? ldl_be_p(row + (x / 3) * 4) : ldl_le_p(row + (x / 3) * 4);
    return (word >> (justified ? 22 - (x % 3) * 10 : (x % 3) * 10)) & 1023;
}

/* even/odd: outputs of the even and odd samples of an interleaved row; odd NULL: all go to even. */
static inline __attribute__((always_inline)) void wl_wave5_row_as(uint8_t *restrict even, uint8_t *restrict odd,
    const uint8_t *restrict row, unsigned n, unsigned packing, bool swapped, bool justified)
{
#define WL_PUT(to, at, value) \
    do { if (packing) { stw_le_p((to) + (at) * 2, value); } else { (to)[at] = value; } } while (0)
    if (!odd) {
        for (unsigned x = 0; x < n; x++) { WL_PUT(even, x, wl_wave5_sample(row, x, packing, swapped, justified)); }
        return;
    }
    for (unsigned x = 0; x < n / 2; x++) {
        WL_PUT(even, x, wl_wave5_sample(row, 2 * x, packing, swapped, justified));
        WL_PUT(odd, x, wl_wave5_sample(row, 2 * x + 1, packing, swapped, justified));
    }
#undef WL_PUT
}

static void wl_wave5_source_row(uint8_t *even, uint8_t *odd, const uint8_t *row, unsigned n,
                                unsigned packing, bool swapped, bool justified)
{
    switch (packing * 4 + swapped * 2 + justified) {
#define WL_ROW(p, s, j) case (p) * 4 + (s) * 2 + (j): wl_wave5_row_as(even, odd, row, n, p, s, j); break
    WL_ROW(0, 0, 0); WL_ROW(0, 0, 1); WL_ROW(0, 1, 0); WL_ROW(0, 1, 1);
    WL_ROW(1, 0, 0); WL_ROW(1, 0, 1); WL_ROW(1, 1, 0); WL_ROW(1, 1, 1);
    WL_ROW(2, 0, 0); WL_ROW(2, 0, 1); WL_ROW(2, 1, 0); WL_ROW(2, 1, 1);
#undef WL_ROW
    default: g_assert_not_reached();
    }
}
#endif
