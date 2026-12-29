/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdbool.h>
#include "../qemu/nikon-dsp-tracker.h"

enum { W = 176, H = 100, S = 192 };
static uint8_t picture[H * S];
static int16_t model[DSP_TRACK_CELLS], map[DSP_TRACK_CELLS];

/* A grey field with a round face and two dark eyes. */
static void face(int cx, int cy)
{
    memset(picture, 90, sizeof(picture));
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int dx = x - cx, dy = y - cy;
            if (dx * dx + dy * dy < 14 * 14) { picture[y * S + x] = 180; }
            if (dy > -5 && dy < 0 && (dx == -5 || dx == -4 || dx == 5 || dx == 4)) { picture[y * S + x] = 20; }
        }
    }
}

int main(void)
{
    DspTrackImage im = { picture, W, H, S };
    DspTrackWindow w = { 28, 28, 88, 50 };

    face(88, 50);
    assert(dsp_track_learn(&im, &w, model, 4096));
    DspTrackMatch m = dsp_track_search(&im, &w, model, map);
    assert(m.x == 88 && m.y == 50 && m.score > 27900 && map[0] == m.score);

    /* It follows the face; the map wraps around for negative ways. */
    face(98, 43);
    m = dsp_track_search(&im, &w, model, map);
    assert(m.x == 98 && m.y == 43 && m.score > 27900);
    assert(map[(-7 & 63) * DSP_TRACK_SIDE + 10] == m.score && map[0] < m.score);

    /* A part of the new picture is mixed in, the target is still found. */
    w.x = 98; w.y = 43;
    assert(dsp_track_learn(&im, &w, model, 400));
    m = dsp_track_search(&im, &w, model, map);
    assert(m.x == 98 && m.y == 43);

    /* A plain area is no target and gives no match. */
    memset(picture, 90, sizeof(picture));
    m = dsp_track_search(&im, &w, model, map);
    assert(!m.score && m.x == 98 && m.y == 43);
    assert(!dsp_track_learn(&im, &w, model, 4096));
    return 0;
}
