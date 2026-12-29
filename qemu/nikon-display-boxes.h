/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Boxes that the display controller draws itself: 32 frames of any size and 64
 * points of one size. The Nikon ZR shows subject and AF frames with them.
 *
 * Registers of an output (offsets +1800..+1b24, setters 402b4c08, 402b4dc4 and
 * 402b4e54): start, size without the line, line width and colour of each frame,
 * enable bits at +1b10; start of each point, the common size, line width and
 * colour at +1b00..+1b08, enable bits at +1b20 (0..31) and +1b24 (32..63).
 * x sits in the low half of a word, y in the high half. The camera takes the
 * colour from its RGB table when the output is RGB; red is the low byte.
 *
 * Plain C, no QEMU types: tests/test_display_boxes.c runs it on the host. */
#ifndef NIKON_DISPLAY_BOXES_H
#define NIKON_DISPLAY_BOXES_H

#include <stddef.h>
#include <stdint.h>

typedef struct NikonBoxCanvas {
    uint8_t *base;                      /* xRGB, 32 bits a pixel */
    size_t stride;
    unsigned width, height;
    unsigned top, bottom;               /* rows drawn so far: top <= y < bottom */
} NikonBoxCanvas;

static inline void nikon_box_fill(NikonBoxCanvas *c, unsigned x0, unsigned y0, unsigned x1, unsigned y1,
                                  uint32_t pixel)
{
    if (x1 > c->width) { x1 = c->width; }
    if (y1 > c->height) { y1 = c->height; }
    if (x0 >= x1 || y0 >= y1) { return; }
    for (unsigned y = y0; y < y1; y++) {
        uint32_t *row = (uint32_t *)(c->base + y * c->stride);
        for (unsigned x = x0; x < x1; x++) { row[x] = pixel; }
    }
    if (c->bottom <= c->top) {
        c->top = y0;
        c->bottom = y1;
    }
    if (y0 < c->top) { c->top = y0; }
    if (y1 > c->bottom) { c->bottom = y1; }
}

static inline void nikon_box_draw(NikonBoxCanvas *c, uint32_t start, uint32_t size, uint32_t line, uint32_t colour)
{
    unsigned x = start & 0xffff, y = (start >> 16) & 0x3fff;
    unsigned w = size & 0xffff, h = (size >> 16) & 0x3fff;
    unsigned lx = line & 0x3f, ly = (line >> 16) & 0x3f;
    uint32_t pixel = 0xff000000u | (colour & 0xff) << 16 | (colour & 0xff00) | ((colour >> 16) & 0xff);
    if (!w || !h) { return; }
    nikon_box_fill(c, x, y, x + w + lx, y + ly, pixel);
    nikon_box_fill(c, x, y + h, x + w + lx, y + h + ly, pixel);
    nikon_box_fill(c, x, y, x + lx, y + h + ly, pixel);
    nikon_box_fill(c, x + w, y, x + w + lx, y + h + ly, pixel);
}

/* The camera gives its first frame the highest entry: draw it last. */
static inline void nikon_boxes_draw(NikonBoxCanvas *c, uint32_t entries[4][32], const uint32_t points[64],
                                    const uint32_t geometry[6])
{
    for (unsigned i = 0; i < 64; i++) {
        if (geometry[4 + i / 32] >> (i % 32) & 1) {
            nikon_box_draw(c, points[i], geometry[0], geometry[1], geometry[2]);
        }
    }
    for (unsigned i = 0; i < 32; i++) {
        if (geometry[3] >> i & 1) {
            nikon_box_draw(c, entries[0][i], entries[1][i], entries[2][i], entries[3][i]);
        }
    }
}

#endif /* NIKON_DISPLAY_BOXES_H */
