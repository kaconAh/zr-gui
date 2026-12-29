/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Subject tracker of DSPS1 (opcode 0x16), plain C so that tests can use it.
 *
 * The C2.00 caller (412029a4, 41333384) treats it as a correlation filter: it lets the
 * core learn a target at a window of the luma picture and later asks where the target
 * went. The answer (read by 4133108c) is the new centre, a score and a map of 64 x 64
 * signed responses, with "not moved" at element 0 and both axes wrapping around.
 *
 * The filter of the original core is not known. This is normalised correlation of the
 * picture itself, so a target is only found if it is really in the picture. */
#ifndef NIKON_DSP_TRACKER_H
#define NIKON_DSP_TRACKER_H

#include <stdint.h>
#include <string.h>
#include <math.h>

#define DSP_TRACK_SIDE 64
#define DSP_TRACK_CELLS (DSP_TRACK_SIDE * DSP_TRACK_SIDE)
#define DSP_TRACK_GRID 16
/* A perfect match. The caller grades scores in steps from 5000 to 20000. */
#define DSP_TRACK_FULL_SCORE 28000

enum { DSP_TRACK_LEARN = 3, DSP_TRACK_UPDATE = 4, DSP_TRACK_SEARCH = 5, DSP_TRACK_NONE = 6 };

typedef struct DspTrackImage { const uint8_t *pixels; int width, height, stride; } DspTrackImage;
typedef struct DspTrackWindow { int w, h, x, y; } DspTrackWindow;
typedef struct DspTrackMatch { int x, y, score; } DspTrackMatch;

static inline int dsp_track_pixel(const DspTrackImage *im, int x, int y)
{
    x = x < 0 ? 0 : x >= im->width ? im->width - 1 : x;
    y = y < 0 ? 0 : y >= im->height ? im->height - 1 : y;
    return im->pixels[y * im->stride + x];
}
/* Half of the compared area: the target and as much of its surroundings. */
static inline int dsp_track_reach(int size) { return size < 8 ? 8 : size > 31 ? 31 : size; }
static inline int dsp_track_step(int reach, int i)
{
    return (2 * i + 1) * reach / DSP_TRACK_GRID - reach;
}

/* The 64 x 64 pixels around the target, in 1/16 levels; rate/4096 of the new picture is
 * mixed into the old one (4096 = learn). False if there is nothing to recognise. */
static bool dsp_track_learn(const DspTrackImage *im, const DspTrackWindow *w,
                            int16_t *model, unsigned rate)
{
    int64_t sum = 0, square = 0;
    int rx = dsp_track_reach(w->w), ry = dsp_track_reach(w->h);
    for (int y = 0; y < DSP_TRACK_SIDE; y++) {
        for (int x = 0; x < DSP_TRACK_SIDE; x++) {
            int16_t *m = &model[y * DSP_TRACK_SIDE + x];
            int now = 16 * dsp_track_pixel(im, w->x + x - 32, w->y + y - 32);
            *m = rate >= 4096 ? now : *m + (now - *m) * (int)rate / 4096;
        }
    }
    for (int j = 0; j < DSP_TRACK_GRID; j++) {
        for (int i = 0; i < DSP_TRACK_GRID; i++) {
            int v = model[(32 + dsp_track_step(ry, j)) * DSP_TRACK_SIDE + 32 + dsp_track_step(rx, i)];
            sum += v; square += v * v;
        }
    }
    const int n = DSP_TRACK_GRID * DSP_TRACK_GRID;
    /* Less than one level of deviation is a plain area. */
    return square * n - sum * sum > (int64_t)n * n * 16 * 16;
}

static DspTrackMatch dsp_track_search(const DspTrackImage *im, const DspTrackWindow *w,
                                      const int16_t *model, int16_t *map)
{
    enum { N = DSP_TRACK_GRID * DSP_TRACK_GRID };
    float target[N], mean = 0, norm = 0, best = 0;
    int ox[DSP_TRACK_GRID], oy[DSP_TRACK_GRID], bx = 0, by = 0;
    int rx = dsp_track_reach(w->w), ry = dsp_track_reach(w->h);

    memset(map, 0, DSP_TRACK_CELLS * sizeof(*map));
    for (int i = 0; i < DSP_TRACK_GRID; i++) {
        ox[i] = dsp_track_step(rx, i); oy[i] = dsp_track_step(ry, i);
    }
    for (int k = 0; k < N; k++) {
        target[k] = model[(32 + oy[k / DSP_TRACK_GRID]) * DSP_TRACK_SIDE + 32 + ox[k % DSP_TRACK_GRID]];
        mean += target[k] / N;
    }
    for (int k = 0; k < N; k++) { target[k] -= mean; norm += target[k] * target[k]; }
    /* Every second position first, then all positions around the best one. */
    for (int pass = 0; pass < 2; pass++) {
        int x0 = pass ? bx - 1 : -32, x1 = pass ? bx + 1 : 30, y0 = pass ? by - 1 : -32,
            y1 = pass ? by + 1 : 30, step = pass ? 1 : 2;
        for (int dy = y0; dy <= y1; dy += step) {
            for (int dx = x0; dx <= x1; dx += step) {
                float sum = 0, square = 0, cross = 0;
                if (dx < -32 || dx > 31 || dy < -32 || dy > 31 ||
                        w->x + dx < 0 || w->x + dx >= im->width ||
                        w->y + dy < 0 || w->y + dy >= im->height) { continue; }
                for (int k = 0; k < N; k++) {
                    float v = dsp_track_pixel(im, w->x + dx + ox[k % DSP_TRACK_GRID],
                                              w->y + dy + oy[k / DSP_TRACK_GRID]);
                    sum += v; square += v * v; cross += v * target[k];
                }
                float spread = square - sum * sum / N;
                float r = spread < N || norm <= 0 ? 0 : cross / sqrtf(spread * norm);
                int16_t value = r <= 0 ? 0 : (int16_t)(r * DSP_TRACK_FULL_SCORE);
                for (int j = 0; j < step; j++) {
                    for (int i = 0; i < step; i++) {
                        map[((dy + j) & 63) * DSP_TRACK_SIDE + ((dx + i) & 63)] = value;
                    }
                }
                /* Of equal places take the nearest one. */
                if (r > best + 1e-4f || (r > best - 1e-4f && r > 0 &&
                        dx * dx + dy * dy < bx * bx + by * by)) {
                    best = r; bx = dx; by = dy;
                }
            }
        }
    }
    return (DspTrackMatch){ w->x + bx, w->y + by, best <= 0 ? 0 : (int)(best * DSP_TRACK_FULL_SCORE) };
}
#endif
