/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdlib.h>
#include "../qemu/nikon-zr-pdaf-zones.h"

enum { W = 2208, H = 1472, COLS = 23, ROWS = 13 };

static uint32_t get(const uint8_t *p, unsigned n)
{
    uint32_t v = 0;
    while (n--) { v = v << 8 | p[n]; }
    return v;
}

/* Lag of the smallest difference, -32..32. */
static int minimum(const uint8_t *record)
{
    int best = 0;
    for (int i = 1; i < ZR_PDAF_LAGS; i++) {
        if (get(record + 0x18 + 4 * i, 4) < get(record + 0x18 + 4 * best, 4)) { best = i; }
    }
    return best - ZR_PDAF_LAGS / 2;
}

int main(void)
{
    uint16_t *raw = malloc(W * H * 2);
    ZrPdafZone *z = malloc(sizeof(*z));
    uint8_t r[ZR_PDAF_RECORD];
    uint32_t seed = 1, level = 4000;
    assert(raw && z);

    /* Textured scene: blocks of random brightness, different on every line pair. */
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            if (!(x % 12)) { seed = seed * 1103515245u + 12345u; level = 1000 + (seed >> 16) % 12000; }
            raw[y * W + x] = (uint16_t)level;
        }
    }
    for (int row = 0; row < ROWS; row += 6) {
        for (int col = 0; col < COLS; col += 11) {
            zr_pdaf_zone_scan(z, raw, W, H, 16383, col, row, COLS, ROWS);
            for (unsigned k = 0; k < 2 * ZR_PDAF_GROUPS; k++) {
                static const int phase[] = { 0, 256, -256, 5 * 256, -20 * 256 };
                for (unsigned i = 0; i < 5; i++) {
                    zr_pdaf_zone_record(z, k, phase[i], r);
                    /* opposite displacement in the two pupil pairs, none in focus */
                    assert(minimum(r) == (k & 1 ? phase[i] : -phase[i]) / 256);
                    assert(get(r + 2, 2) == 0x100 && (get(r + 4, 2) >> 8 & 0x3f) == ZR_PDAF_LINES);
                    assert(get(r + 8, 2) > 2000);
                }
            }
            zr_pdaf_zone_record(z, 8, 0, r);                    /* not modelled: not measured */
            for (unsigned i = 0; i < sizeof(r); i++) { assert(!r[i]); }
        }
    }

    /* A flat scene has no contrast and no minimum: never a focus result. */
    for (int i = 0; i < W * H; i++) { raw[i] = 8000; }
    zr_pdaf_zone_scan(z, raw, W, H, 16383, 11, 6, COLS, ROWS);
    for (int phase = -512; phase <= 512; phase += 512) {
        zr_pdaf_zone_record(z, 0, phase, r);
        assert(get(r + 8, 2) == 0);
        for (int i = 0; i < ZR_PDAF_LAGS; i++) { assert(!get(r + 0x18 + 4 * i, 4)); }
    }
    free(z);
    free(raw);
    return 0;
}
