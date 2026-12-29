/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include "../qemu/nikon-display-boxes.h"

enum { W = 1280, H = 800 };
static uint32_t screen[H][W];

static void draw(uint32_t entries[4][32], const uint32_t *points, const uint32_t *geometry, NikonBoxCanvas *c)
{
    memset(screen, 0, sizeof(screen));
    *c = (NikonBoxCanvas){ .base = (uint8_t *)screen, .stride = sizeof(screen[0]), .width = W, .height = H };
    nikon_boxes_draw(c, entries, points, geometry);
}

int main(void)
{
    static uint32_t entries[4][32], points[64], geometry[6];
    NikonBoxCanvas c;

    /* As C2.00 writes the frame of a face: 194 x 194 with a line of 6. */
    entries[0][31] = 0x00e20220;
    entries[1][31] = 0x00bc00bc;
    entries[2][31] = 0x00060006;
    entries[3][31] = 0x00102030;
    draw(entries, points, geometry, &c);
    assert(c.bottom == c.top && !screen[226][544]);         /* not enabled */
    geometry[3] = 1u << 31;
    draw(entries, points, geometry, &c);
    assert(c.top == 226 && c.bottom == 420);
    unsigned count = 0;
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            bool in = x >= 544 && x < 738 && y >= 226 && y < 420;
            bool hole = x >= 550 && x < 732 && y >= 232 && y < 414;
            assert(screen[y][x] == (in && !hole ? 0xff302010u : 0));
            count += !!screen[y][x];
        }
    }
    assert(count == 194 * 194 - 182 * 182);

    /* The higher entry lies on top. */
    entries[0][30] = 0x00e20240;
    entries[1][30] = 0x00bc00bc;
    entries[2][30] = 0x00060006;
    entries[3][30] = 0x000000ff;
    geometry[3] |= 1u << 30;
    draw(entries, points, geometry, &c);
    assert(screen[226][576] == 0xff302010u && screen[226][765] == 0xffff0000u);

    /* Points share size, line and colour; the second word enables 32..63. */
    geometry[3] = 0;
    geometry[0] = 0x00100010;
    geometry[1] = 0x00020002;
    geometry[2] = 0x0000ff00;
    points[0] = 0x00640064;
    points[33] = 0x00c800c8;
    points[34] = 0x01000100;
    geometry[4] = 1;
    geometry[5] = 2;
    draw(entries, points, geometry, &c);
    assert(screen[100][100] == 0xff00ff00u && screen[117][117] == 0xff00ff00u && !screen[118][118]);
    assert(screen[200][200] == 0xff00ff00u && !screen[256][256] && !screen[110][110]);

    /* Boxes at the border are cut, boxes outside are not drawn. */
    memset(geometry, 0, sizeof(geometry));
    geometry[3] = 3;
    entries[0][0] = 0x03100500 - 0x10;
    entries[0][1] = 0x3fffffff;
    for (unsigned i = 0; i < 2; i++) {
        entries[1][i] = 0x00400040;
        entries[2][i] = 0x00040004;
        entries[3][i] = 0x00ffffff;
    }
    draw(entries, points, geometry, &c);
    assert(c.top == 784 && c.bottom == H && screen[784][1279] == 0xffffffffu && screen[799][1264] == 0xffffffffu);
    return 0;
}
