/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "../qemu/nikon-gdma-window.h"

int main(void)
{
    const uint32_t size = 0x20000000;
    NikonGdmaWindow w[] = {
        {0x40000000, size, UINT64_C(0x800000000)},
        {0x60000000, size, UINT64_C(0x820000000)},  /* continues [0] */
        {0x80000000, size, UINT64_C(0x8c0000000)},  /* physical jump */
        {0xc0000000, size, UINT64_C(0xa00000000)},  /* hole before it */
        {0xe0000000, size, UINT64_C(0xa20000000)},
    };
    uint64_t phys = 0;

    assert(nikon_gdma_translate(w, 5, 0x40001000, 0x1000, &phys) &&
           phys == UINT64_C(0x800001000));
    /* ends exactly at the window end: one window */
    assert(nikon_gdma_translate(w, 5, 0x5ffff000, 0x1000, &phys) &&
           phys == UINT64_C(0x81ffff000));
    /* one byte further, and the size seen in HEVC resume */
    assert(nikon_gdma_translate(w, 5, 0x5ffff000, 0x1001, &phys) &&
           phys == UINT64_C(0x81ffff000));
    assert(nikon_gdma_translate(w, 5, 0x5ff40295, 0x1be29c, &phys) &&
           phys == UINT64_C(0x81ff40295));
    /* across three windows the last one is elsewhere */
    phys = 7;
    assert(!nikon_gdma_translate(w, 5, 0x7ffff000, 0x2000, &phys));
    assert(!nikon_gdma_translate(w, 5, 0x9ffff000, 0x2000, &phys));
    assert(!nikon_gdma_translate(w, 5, 0xa0000000, 0x10, &phys));
    assert(!nikon_gdma_translate(w, 5, 0xfffff000, 0x2000, &phys));
    assert(!nikon_gdma_translate(w, 5, 0x40000000, 0, &phys));
    assert(phys == 7);
    /* a later window that holds the whole range keeps precedence */
    NikonGdmaWindow o[] = {
        {0x40000000, 0x1000, UINT64_C(0x800000000)},
        {0x40000000, size, UINT64_C(0xa00000000)},
    };
    assert(nikon_gdma_translate(o, 2, 0x40000800, 0x1000, &phys) &&
           phys == UINT64_C(0xa00000800));
    puts("GDMA windows: OK");
    return 0;
}
