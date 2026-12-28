/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Scene "lutchart": mid-tone patches and the frame number, for tools/lut_pixels.py.
 * The same picture as lut_pixels.scene_rgb(), tests/test_lut_pixels.py compares them. */
#ifndef NIKON_ZR_LUTCHART_H
#define NIKON_ZR_LUTCHART_H

#include <stdint.h>
#include <string.h>

/* cx 0..599, cy 0..399: Bayer cells of the 1200x800 scene. */
static inline void zr_lutchart_cell(unsigned number, unsigned cx, unsigned cy, uint8_t rgb[3])
{
    static const uint8_t patch[8][3] = {
        {70, 70, 70}, {120, 95, 80}, {60, 75, 105}, {65, 100, 65},
        {115, 60, 60}, {125, 115, 70}, {95, 70, 105}, {120, 120, 120},
    };
    memset(rgb, 60, 3);
    if (cx < 60 || cx >= 540 || cy < 108) {
        return;
    }
    unsigned y = (cy - 108) % 64;                       /* three bands inside a 16:9 crop */
    if (cy >= 292 || y >= 56) {
        return;
    }
    if (y < 32) {
        memcpy(rgb, patch[(cx - 60) / 60], 3);
        return;
    }
    number &= 255;                                      /* white black, 8 + 4 bits, black white */
    unsigned check = ((number ^ number >> 4) * 7 + 5) & 15;
    unsigned bits = 0x8001 | number << 6 | check << 2;
    memset(rgb, bits >> (15 - (cx - 60) / 30) & 1 ? 220 : 30, 3);
}

#endif
