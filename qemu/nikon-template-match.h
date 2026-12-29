/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Template matching block (15280000, INTID 311), plain C so that tests can use it.
 *
 * The subject tracker of C2.00 (4133aaa8, driver 40e77878..40e782a4) gives it the three
 * planes of a small picture and up to eight targets. A target is a square of count x count
 * samples; a sample is the sum of a block x block area times the weight of the plane
 * (1/2048 units, as the firmware computes its templates). The answer is the sum of
 * absolute differences for every position and the five best positions per target.
 *
 * Read from the driver: registers, picture, template and map layouts, result format.
 * Assumed: the scale of the results (sum x norm / 2048; norm is 16448 / area) and that
 * the five results are simply the five lowest ones, the nearest to the last position first
 * when they are equal. Not understood and not used: the third byte of each target
 * position, and three numbers at +24 and at +50 that are always 0 and 0x800. */
#ifndef NIKON_TEMPLATE_MATCH_H
#define NIKON_TEMPLATE_MATCH_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define TM_PLANES 3u
#define TM_TARGETS 8u
#define TM_BEST 5u
#define TM_CONTEXTS 4u
#define TM_CONTEXT_BASE(n) (0x40u + (n) * 0x400u)
#define TM_TEMPLATE_BYTES (TM_PLANES * 0x240u)      /* plane, target, 6 rows of 6 samples */

typedef struct TmJob {
    unsigned width, height;             /* searched area */
    unsigned block, count, targets;
    uint32_t weight[TM_PLANES], norm[TM_PLANES];
    unsigned near_x[TM_TARGETS], near_y[TM_TARGETS];
    uint64_t image[TM_PLANES], pattern, block_map[TM_PLANES], plane_map[TM_PLANES], sum_map;
    unsigned stride, map_stride;        /* bytes; 16-bit elements */
    unsigned plane_step, sum_step;      /* bytes from one target's map to the next */
    unsigned map_w, map_h;
} TmJob;

typedef struct TmBest { uint16_t score; uint8_t x, y; } TmBest;

static inline uint64_t tm_address(const uint32_t *r)
{
    return r[0] | (uint64_t)(r[1] & 15) << 32;
}

/* r: the registers of one context. False if the job makes no sense. */
static inline bool tm_job_decode(const uint32_t *r, TmJob *j)
{
    memset(j, 0, sizeof(*j));
    j->width = r[0] & 0xff;
    j->height = r[0] >> 8 & 0x7f;
    j->block = (r[1] >> 8 & 7) + 1;
    j->targets = (r[5] >> 4 & 7) + 1;
    j->count = (r[5] >> 8 & 7) + 1;
    for (unsigned p = 0; p < TM_PLANES; p++) {
        j->weight[p] = r[2 + p] & 0xfff;
        j->norm[p] = r[6 + p] & 0xfff;
        j->image[p] = tm_address(&r[(0x5c + p * 8) / 4]);
        j->block_map[p] = tm_address(&r[(0x84 + p * 8) / 4]);
        j->plane_map[p] = tm_address(&r[(0x9c + p * 8) / 4]);
    }
    for (unsigned t = 0; t < TM_TARGETS; t++) {
        j->near_x[t] = r[0x30 / 4 + t] >> 11 & 0xff;
        j->near_y[t] = r[0x30 / 4 + t] >> 19 & 0x7f;
    }
    j->stride = r[0x74 / 4] & 0x3fff;
    j->map_stride = (r[0x78 / 4] & 0x3fff) * 2;
    j->pattern = tm_address(&r[0x7c / 4]);
    j->plane_step = r[0xb4 / 4];
    j->sum_map = tm_address(&r[0xbc / 4]);
    j->sum_step = r[0xc4 / 4];
    unsigned side = j->block * j->count;
    if (j->count > 6 || side > j->width || side > j->height || j->stride < j->width) { return false; }
    j->map_w = j->width - side + 1;
    j->map_h = j->height - side + 1;
    return j->map_stride >= (j->width - j->block + 1) * 2;
}

/* Weighted sum of every block x block area, in the units of the templates. */
static inline void tm_block_sums(const TmJob *j, unsigned plane, const uint8_t *image, uint16_t *block)
{
    unsigned n = j->block, w = j->width - n + 1;
    uint32_t column[256] = { 0 };
    for (unsigned y = 0; y < j->height; y++) {
        const uint8_t *in = image + y * j->stride, *out = y >= n ? in - n * j->stride : NULL;
        uint32_t sum = 0;
        for (unsigned x = 0; x < j->width; x++) { column[x] += in[x] - (out ? out[x] : 0); }
        if (y + 1 < n) { continue; }
        uint16_t *row = block + (y + 1 - n) * w;
        for (unsigned x = 0; x < j->width; x++) {
            sum += column[x] - (x >= n ? column[x - n] : 0);
            uint32_t value = sum * j->weight[plane] >> 11;
            if (x + 1 >= n) { row[x + 1 - n] = value > 0x7fff ? 0x7fff : value; }
        }
    }
}

/* Differences of one target in one plane for all positions, map_w x map_h elements. */
static inline void tm_plane_sums(const TmJob *j, unsigned plane, const uint16_t *block,
                                 const uint8_t *pattern, uint16_t *out)
{
    unsigned w = j->width - j->block + 1;
    uint32_t row[256];
    for (unsigned y = 0; y < j->map_h; y++) {
        memset(row, 0, sizeof(row));
        for (unsigned v = 0; v < j->count; v++) {
            const uint16_t *line = block + (y + v * j->block) * w;
            for (unsigned u = 0; u < j->count; u++) {
                const uint8_t *p = pattern + v * 12 + u * 2;
                int want = p[0] | p[1] << 8;
                const uint16_t *at = line + u * j->block;
                for (unsigned x = 0; x < j->map_w; x++) {
                    int d = at[x] - want;
                    row[x] += d < 0 ? -d : d;
                }
            }
        }
        for (unsigned x = 0; x < j->map_w; x++) {
            uint64_t value = (uint64_t)row[x] * j->norm[plane] >> 11;
            out[y * j->map_w + x] = value > 0xffff ? 0xffff : value;
        }
    }
}

static inline void tm_finish(const TmJob *j, unsigned target, const uint32_t *sum, uint16_t *map,
                             TmBest best[TM_BEST])
{
    uint64_t key[TM_BEST];
    memset(key, 0xff, sizeof(key));
    memset(best, 0, TM_BEST * sizeof(*best));
    for (unsigned k = 0; k < TM_BEST; k++) { best[k].score = 0xffff; }
    for (unsigned y = 0; y < j->map_h; y++) {
        for (unsigned x = 0; x < j->map_w; x++) {
            uint32_t v = sum[y * j->map_w + x];
            v = v > 0xffff ? 0xffff : v;
            map[y * j->map_w + x] = v;
            int dx = (int)x - (int)j->near_x[target], dy = (int)y - (int)j->near_y[target];
            uint64_t now = (uint64_t)v << 32 | (uint32_t)(dx * dx + dy * dy);
            if (now >= key[TM_BEST - 1]) { continue; }
            unsigned k = TM_BEST - 1;
            for (; k && key[k - 1] > now; k--) { key[k] = key[k - 1]; best[k] = best[k - 1]; }
            key[k] = now;
            best[k] = (TmBest){ v, x, y };
        }
    }
}

/* Result registers: scores at +1c0, positions (x low byte, y high byte) at +2c0. */
static inline void tm_put_best(uint32_t *r, unsigned target, const TmBest best[TM_BEST])
{
    for (unsigned k = 0; k < TM_BEST; k++) {
        r[0x1c0 / 4 + target * TM_BEST + k] = best[k].score;
        r[0x2c0 / 4 + target * TM_BEST + k] = best[k].x | best[k].y << 8;
    }
}
#endif
