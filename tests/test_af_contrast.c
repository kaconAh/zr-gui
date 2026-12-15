/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdlib.h>
#include "../qemu/nikon-zr-af-contrast.h"

enum { W = 2208, H = 1472 };

static uint32_t word(const uint8_t *p, unsigned i)
{
    p += 4 * i;
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

int main(void)
{
    uint16_t *raw = malloc(W * H * 2);
    ZrCdafWindow window = { 868, 514, 1150, 826 }, outside = { 1900, 1200, 2400, 1600 }, none = { 0 };
    ZrCdafSums along, across;
    uint8_t r[0x28], cell[0x28], b[0x18];
    uint32_t seed = 1;
    assert(raw);

    for (int i = 0; i < W * H; i++) {
        if (!(i % 4)) { seed = seed * 1103515245u + 12345u; }
        raw[i] = (uint16_t)(2000 + (seed >> 16) % 8000);
    }
    zr_cdaf_scan(&along, raw, W, H, 16383, &window, false);
    zr_cdaf_scan(&across, raw, W, H, 16383, &window, true);
    assert(along.count > 1000 && along.count == across.count && along.luma == across.luma);

    /* Every filter peaks in focus, falls to both sides alike; the brightness does not change. */
    uint32_t focus[10], last[10];
    zr_cdaf_record(&along, 0, r, sizeof(r));
    for (unsigned i = 0; i < 10; i++) { focus[i] = last[i] = word(r, i); }
    assert(focus[2] == along.luma && focus[3] == along.count && focus[0] <= 0xfff);
    for (int d = 8; d <= 800; d += 8) {
        zr_cdaf_record(&along, d, r, sizeof(r));
        zr_cdaf_record_across(&across, d, b);
        for (unsigned i = 4; i < 10; i++) {
            assert(word(r, i) <= last[i] && (i & 1 || word(r, i) < last[i]));
            last[i] = word(r, i);
        }
        assert(word(r, 2) == focus[2] && word(r, 3) == focus[3] && word(b, 0) == across.luma);
        uint8_t m[0x28];
        zr_cdaf_record(&along, -d, m, sizeof(m));
        assert(!memcmp(m, r, sizeof(r)));
    }
    /* The finest filter (w8) loses its response first, the coarsest (w4) last. */
    zr_cdaf_record(&along, 64, r, sizeof(r));
    assert((uint64_t)word(r, 8) * focus[6] < (uint64_t)word(r, 6) * focus[8]);
    assert((uint64_t)word(r, 6) * focus[4] < (uint64_t)word(r, 4) * focus[6]);

    /* A grid cell is the start of a window record and nothing more. */
    memset(cell, 0xa5, sizeof(cell));
    zr_cdaf_record(&along, 64, cell, 0x20);
    assert(!memcmp(cell, r, 0x20) && cell[0x20] == 0xa5 && cell[0x27] == 0xa5);

    /* Windows over the edge are cut, an empty one measures nothing. */
    zr_cdaf_scan(&along, raw, W, H, 16383, &outside, true);
    assert(along.count && along.count < 6000);
    zr_cdaf_scan(&along, raw, W, H, 16383, &none, false);
    zr_cdaf_record(&along, 0, r, sizeof(r));
    for (unsigned i = 0; i < sizeof(r); i++) { assert(!r[i]); }

    /* Flat scene: brightness but no contrast at any focus position. */
    for (int i = 0; i < W * H; i++) { raw[i] = 8000; }
    zr_cdaf_scan(&along, raw, W, H, 16383, &window, false);
    for (int d = -64; d <= 64; d += 64) {
        zr_cdaf_record(&along, d, r, sizeof(r));
        assert(word(r, 2));
        for (unsigned i = 4; i < 10; i++) { assert(!word(r, i)); }
    }
    free(raw);
    return 0;
}
