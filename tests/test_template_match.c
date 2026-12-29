/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include "../qemu/nikon-template-match.h"

enum { W = 40, H = 30, S = 48, BLOCK = 2, COUNT = 3, SIDE = BLOCK * COUNT };
static uint8_t image[H * S];
static uint16_t block[W * H], plane[W * H], map[W * H];
static uint32_t sum[W * H];

int main(void)
{
    uint32_t r[0x400 / 4] = { 0 };
    TmJob j;
    r[0] = H << 8 | W;
    r[1] = (BLOCK - 1) << 8;
    r[2] = r[3] = r[4] = 2048;                      /* weight 1 */
    r[5] = (COUNT - 1) << 8 | 1 << 4;               /* two targets */
    r[6] = r[7] = r[8] = 2048;
    r[0x34 / 4] = 11 << 19 | 21 << 11;
    r[0x5c / 4] = 0x1000; r[0x60 / 4] = 0xa;
    r[0x74 / 4] = S;
    r[0x78 / 4] = W;
    assert(tm_job_decode(r, &j));
    assert(j.width == W && j.height == H && j.block == BLOCK && j.count == COUNT && j.targets == 2);
    assert(j.near_x[1] == 21 && j.near_y[1] == 11 && j.image[0] == UINT64_C(0xa00001000));
    assert(j.map_w == W - SIDE + 1 && j.map_h == H - SIDE + 1 && j.map_stride == W * 2);

    for (uint32_t i = 0, v = 1; i < sizeof(image); i++) { v = v * 1103515245u + 12345; image[i] = v >> 24; }
    tm_block_sums(&j, 0, image, block);
    unsigned bw = W - BLOCK + 1;
    assert(block[5 * bw + 7] == image[5 * S + 7] + image[5 * S + 8] + image[6 * S + 7] + image[6 * S + 8]);

    /* The template cut out at 17, 9 is found there with no difference. */
    uint8_t pattern[0x240] = { 0 };
    for (unsigned v = 0; v < COUNT; v++) {
        for (unsigned u = 0; u < COUNT; u++) {
            uint16_t value = block[(9 + v * BLOCK) * bw + 17 + u * BLOCK];
            pattern[v * 12 + u * 2] = value;
            pattern[v * 12 + u * 2 + 1] = value >> 8;
        }
    }
    TmBest best[TM_BEST];
    tm_plane_sums(&j, 0, block, pattern, plane);
    for (unsigned i = 0; i < j.map_w * j.map_h; i++) { sum[i] = plane[i]; }
    tm_finish(&j, 1, sum, map, best);
    assert(best[0].score == 0 && best[0].x == 17 && best[0].y == 9 && map[9 * j.map_w + 17] == 0);
    for (unsigned k = 1; k < TM_BEST; k++) { assert(best[k].score >= best[k - 1].score); }
    tm_put_best(r, 1, best);
    assert(r[0x1c0 / 4 + 5] == 0 && r[0x2c0 / 4 + 5] == (9 << 8 | 17));

    /* Equal places: the one nearest to the last position. */
    memset(sum, 0, sizeof(sum));
    tm_finish(&j, 1, sum, map, best);
    assert(best[0].x == 21 && best[0].y == 11);

    r[5] = 7 << 8;                                  /* larger than the template memory */
    assert(!tm_job_decode(r, &j));
    r[5] = (COUNT - 1) << 8;
    r[0] = H << 8 | 4;                              /* smaller than the target */
    assert(!tm_job_decode(r, &j));
    return 0;
}
