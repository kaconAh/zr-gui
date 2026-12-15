/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NIKON_GDMA_WINDOW_H
#define NIKON_GDMA_WINDOW_H

/* One programmed bus window of a general DMA direction. */
typedef struct NikonGdmaWindow {
    uint32_t start;     /* local 32-bit address */
    uint32_t span;
    uint64_t phys;
} NikonGdmaWindow;

/* Translate [local, local + bytes). A window that holds the whole range wins,
 * in table order. Otherwise the range may run from one window into the next:
 * that is accepted only when the windows really continue each other, locally
 * and physically, so the caller can copy one linear range. A hole, a jump in
 * physical addresses or the end of the 32-bit space is no translation. */
static bool nikon_gdma_translate(const NikonGdmaWindow *w, unsigned count,
                                 uint32_t local, uint64_t bytes, uint64_t *phys)
{
    uint64_t done = 0, first = 0;

    if (!bytes) {
        return false;
    }
    for (unsigned i = 0; i < count; i++) {
        if (local >= w[i].start && local - w[i].start < w[i].span &&
            bytes <= w[i].span - (local - w[i].start)) {
            *phys = w[i].phys + (local - w[i].start);
            return true;
        }
    }
    while (done < bytes) {
        uint64_t at = (uint64_t)local + done;
        unsigned i;

        for (i = 0; i < count; i++) {
            if (at >= w[i].start && at - w[i].start < w[i].span) {
                break;
            }
        }
        if (i == count) {
            return false;
        }
        uint64_t piece = w[i].phys + (at - w[i].start);
        if (!done) {
            first = piece;
        } else if (piece != first + done) {
            return false;
        }
        done += w[i].span - (at - w[i].start);
    }
    *phys = first;
    return true;
}

#endif
