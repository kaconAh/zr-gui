/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Zone correlation records of the ZR phase detection AF hardware.
 *
 * The AF block does not hand L/R pixels to the firmware. For every zone it
 * writes 17 records of 0x120 bytes (C2.00 reads them in 0x41011970,
 * 0x41011b28 and 0x41012720, seen with 0x4100a518 run on a guest RAM image):
 *   +0x02 bit 8   record holds a correlation
 *   +0x04 bits 0..3 (clipped lines, 0 here), bits 8..13 accumulated lines
 *   +0x08 u16     contrast (sum of neighbour differences)
 *   +0x18 u32[65] sum of absolute differences for lags -32..32
 * Records 0,2,4,6 and 1,3,5,7 are the two opposite pupil pairs; the firmware
 * takes the difference of their minima as the defocus, and rejects zones with
 * low contrast, a shallow or an ambiguous minimum by itself.
 *
 * Here the correlation is computed from the RAW scene shown to the sensor:
 * the two pupil images are the same scene lines shifted against each other by
 * the phase. A flat scene therefore gives no usable zone, as on a camera. */
#ifndef NIKON_ZR_PDAF_ZONES_H
#define NIKON_ZR_PDAF_ZONES_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ZR_PDAF_RECORD      0x120u
#define ZR_PDAF_LAGS        65          /* -32..32 */
#define ZR_PDAF_GROUPS      4           /* line groups of a zone, one per record pair */
#define ZR_PDAF_LINES       4           /* lines of one group */
#define ZR_PDAF_SAMPLES     64          /* correlated samples of one line */
#define ZR_PDAF_REACH       72          /* longest own shift of the scene kept */
#define ZR_PDAF_GRID_MAX    1024u       /* zones */

typedef struct ZrPdafZone {
    uint32_t sad[ZR_PDAF_GROUPS][2 * ZR_PDAF_REACH + 1];   /* scene against itself, shift -REACH..REACH */
} ZrPdafZone;

/* One 14-bit line sample at u (same-colour pixels * 256), linear between neighbours. */
static inline int zr_pdaf_sample(const uint16_t *row, int width, int64_t u, uint32_t white)
{
    int64_t last = ((int64_t)width / 2 - 2) * 256;
    u = u < 0 ? 0 : u > last ? last : u;
    uint32_t x = (uint32_t)(u >> 8) * 2, f = (uint32_t)u & 255;
    return (int)(((uint64_t)(row[x] * (256 - f) + row[x + 2] * f) * 16383u / white) >> 8);
}

static inline void zr_pdaf_zone_scan(ZrPdafZone *z, const uint16_t *samples, int width, int height,
                                     uint32_t white, int col, int row, int cols, int rows)
{
    enum { N = ZR_PDAF_SAMPLES + 2 * ZR_PDAF_REACH };
    /* 128 samples span a zone, about one same-colour pixel of the 6048 px sensor each;
     * a scene file with fewer pixels is stretched over the sensor. */
    int64_t centre = (int64_t)(2 * col + 1) * width * 256 / (4 * cols);
    int y0 = (int)(((int64_t)row * height) / rows), zh = height / rows;
    memset(z, 0, sizeof(*z));
    for (int g = 0; g < ZR_PDAF_GROUPS; g++) {
        for (int l = 0; l < ZR_PDAF_LINES; l++) {
            int y = (y0 + ((g * ZR_PDAF_LINES + l) * 2 + 1) * zh / (2 * ZR_PDAF_GROUPS * ZR_PDAF_LINES)) & ~1;
            int s[N];
            y = y > height - 1 ? height - 1 : y;
            for (int i = 0; i < N; i++) {
                s[i] = zr_pdaf_sample(samples + (size_t)y * width, width,
                                      centre + (int64_t)(i - N / 2) * width * 256 / (256 * cols), white);
            }
            for (int k = 0; k <= 2 * ZR_PDAF_REACH; k++) {
                uint32_t sum = 0;
                for (int i = 0; i < ZR_PDAF_SAMPLES; i++) {
                    int d = s[ZR_PDAF_REACH + i] - s[k + i];
                    sum += (uint32_t)(d < 0 ? -d : d);
                }
                z->sad[g][k] += sum;
            }
        }
    }
}

static inline void zr_pdaf_le(uint8_t *p, uint32_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

/* phase_q8: displacement of the two pupil images in samples * 256, 0 in focus. */
static inline void zr_pdaf_zone_record(const ZrPdafZone *z, unsigned record, int phase_q8, uint8_t out[ZR_PDAF_RECORD])
{
    memset(out, 0, ZR_PDAF_RECORD);
    if (record >= 2 * ZR_PDAF_GROUPS) {
        return;                         /* other line sets are not modelled: marked as not measured */
    }
    const uint32_t *sad = z->sad[record / 2];
    uint32_t contrast = sad[ZR_PDAF_REACH + 1];
    int phase = record & 1 ? -phase_q8 : phase_q8;
    out[3] = 1;
    out[5] = ZR_PDAF_LINES;
    zr_pdaf_le(out + 8, contrast > 0xffff ? 0xffff : contrast, 2);
    for (int lag = 0; lag < ZR_PDAF_LAGS; lag++) {
        int at = (lag - ZR_PDAF_LAGS / 2 + ZR_PDAF_REACH) * 256 + phase;
        at = at < 0 ? 0 : at > (2 * ZR_PDAF_REACH - 1) * 256 ? (2 * ZR_PDAF_REACH - 1) * 256 : at;
        uint64_t v = (uint64_t)sad[at >> 8] * (256 - (at & 255)) + (uint64_t)sad[(at >> 8) + 1] * (at & 255);
        zr_pdaf_le(out + 0x18 + 4 * lag, (uint32_t)(v >> 8), 4);
    }
}

#endif
