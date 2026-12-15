/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Contrast records of the ZR autofocus statistics hardware.
 *
 * After phase detection C2.00 finishes AF-S with a contrast scan (AFSVC state
 * 5, 0x40fe898c). Its values come from a buffer of the live view frame
 * (frame ring entry +0x38), which the hardware fills:
 *   +0x00 3 x 0x28  windows, differences along the line   (reader 0x40fe0a58)
 *   +0x80 3 x 0x18  windows, differences across the lines (reader 0x40fe0a58)
 *   +0xd0 81 x 0x20 grid of 9 x 9 cells, the first 0x20 bytes of a window
 *                   record each (reader 0x40fe0b4c)
 * Window record: w0/w1 packed sums and a 12-bit peak, w2 brightness sum used
 * as the divisor, w3 sample count, then filter sum / line peak pairs w4 w5,
 * w6 w7, w8 w9. Record across the lines: brightness sum, count and the three
 * filter sums in w2, w3, w4. The meaning follows from how 0x40ff7594 divides
 * and averages the fields; which filter is the finest is not visible in the
 * firmware and is an assumption here.
 *
 * The sums are measured in the RAW scene shown to the sensor, each filter then
 * loses its response with the defocus, the finest one first. A flat scene has
 * nothing to focus on, as on a camera. */
#ifndef NIKON_ZR_AF_CONTRAST_H
#define NIKON_ZR_AF_CONTRAST_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ZR_CDAF_FILTERS     3
#define ZR_CDAF_WINDOWS     3
#define ZR_CDAF_CELLS       81
#define ZR_CDAF_ACROSS      0x80u
#define ZR_CDAF_GRID        0xd0u
#define ZR_CDAF_BUF_SIZE    (ZR_CDAF_GRID + ZR_CDAF_CELLS * 0x20u)
/* The firmware gives windows in thirds of sensor pixels. */
#define ZR_CDAF_SENSOR_W    2016
#define ZR_CDAF_SENSOR_H    1344

typedef struct ZrCdafWindow { uint16_t x0, y0, x1, y1; } ZrCdafWindow;

typedef struct ZrCdafSums {
    uint32_t count, luma, luma_peak;
    uint32_t sum[ZR_CDAF_FILTERS], peak[ZR_CDAF_FILTERS];   /* in focus, finest filter first */
} ZrCdafSums;

static inline void zr_cdaf_scan(ZrCdafSums *out, const uint16_t *samples, int width, int height, uint32_t white,
                                const ZrCdafWindow *w, bool across)
{
    int x0 = w->x0 * (int64_t)width / ZR_CDAF_SENSOR_W & ~1, x1 = w->x1 * (int64_t)width / ZR_CDAF_SENSOR_W;
    int y0 = w->y0 * (int64_t)height / ZR_CDAF_SENSOR_H & ~1, y1 = w->y1 * (int64_t)height / ZR_CDAF_SENSOR_H;
    memset(out, 0, sizeof(*out));
    x1 = x1 > width ? width : x1;
    y1 = y1 > height ? height : y1;
    for (int y = y0; y < y1; y += 6) {                      /* one line of a sensor third */
        uint32_t line[ZR_CDAF_FILTERS] = { 0 };
        for (int x = x0; x < x1; x += 6) {
            int at[ZR_CDAF_FILTERS + 1];
            for (int f = 0; f <= ZR_CDAF_FILTERS; f++) {    /* same colour, 2, 4 and 8 pixels away */
                int step = f ? 1 << f : 0, xx = across ? x : x + step, yy = across ? y + step : y;
                xx = xx >= width ? x : xx;
                yy = yy >= height ? y : yy;
                at[f] = (int)((uint64_t)samples[(size_t)yy * width + xx] * 4095u / white);
            }
            for (int f = 0; f < ZR_CDAF_FILTERS; f++) {
                int d = at[f + 1] - at[0];
                line[f] += (uint32_t)(d < 0 ? -d : d);
            }
            out->count++;
            out->luma += (uint32_t)at[0];
            out->luma_peak = (uint32_t)at[0] > out->luma_peak ? (uint32_t)at[0] : out->luma_peak;
        }
        for (int f = 0; f < ZR_CDAF_FILTERS; f++) {
            out->sum[f] += line[f];
            out->peak[f] = line[f] > out->peak[f] ? line[f] : out->peak[f];
        }
    }
}

/* Response left at a defocus given in focus encoder steps. */
static inline uint32_t zr_cdaf_blur(uint32_t v, int defocus, int filter)
{
    int64_t half = 32 << filter;                            /* steps to half the response */
    int64_t d = defocus;
    return (uint32_t)((uint64_t)v * (uint64_t)(half * half) / (uint64_t)(half * half + d * d));
}

static inline void zr_cdaf_put(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static inline uint32_t zr_cdaf_u16(uint32_t v)
{
    return v > 0xffff ? 0xffff : v;
}

/* size 0x28: window record, 0x20: grid cell (the same without the finest filter). */
static inline void zr_cdaf_record(const ZrCdafSums *s, int defocus, uint8_t *out, unsigned size)
{
    uint32_t w[10] = { s->luma_peak & 0xfff, 0, s->luma, s->count };
    for (int f = 0; f < ZR_CDAF_FILTERS; f++) {
        w[8 - 2 * f] = zr_cdaf_blur(s->sum[f], defocus, f);
        w[9 - 2 * f] = zr_cdaf_u16(zr_cdaf_blur(s->peak[f], defocus, f));
    }
    for (unsigned i = 0; i < size / 4 && i < 10; i++) {
        zr_cdaf_put(out + 4 * i, w[i]);
    }
}

static inline void zr_cdaf_record_across(const ZrCdafSums *s, int defocus, uint8_t out[0x18])
{
    uint32_t w[6] = { s->luma, s->count, zr_cdaf_blur(s->sum[2], defocus, 2), zr_cdaf_blur(s->sum[0], defocus, 0),
                      zr_cdaf_blur(s->sum[1], defocus, 1) };
    for (unsigned i = 0; i < 6; i++) {
        zr_cdaf_put(out + 4 * i, w[i]);
    }
}

#endif
