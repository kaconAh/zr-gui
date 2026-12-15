/* SPDX-License-Identifier: GPL-2.0-or-later
 * Encoder bitstream buffer as the ZR driver (C2.00) uses it.
 *
 * CREATE_INSTANCE sets "ring enable" (0x124 bit 9) without "wrap enable"
 * (bit 10): the VPU never returns to the start by itself. When the buffer is
 * full it writes up to the last byte, raises BSBUF_FULL (interrupt bit 15)
 * and waits. The driver reads the write pointer (QUERY 6, selector 1) and
 * gives the next buffer of its list with UPDATE_BS (0x8000), and the rest of
 * the picture continues there. Only a buffer given by CREATE or UPDATE_BS is
 * ever written, and each given byte once, so data the driver has not handed
 * back cannot be overwritten. No QEMU dependency, so that the host test can
 * use it. */
#ifndef NIKON_WAVE5_RING_H
#define NIKON_WAVE5_RING_H
#include <stdint.h>

typedef struct WlWave5Ring {
    uint64_t physical;
    uint32_t bus, size, used;
    uint32_t grants;            /* buffers given so far, CREATE included */
} WlWave5Ring;

static inline void wl_ring_grant(WlWave5Ring *b, uint64_t physical, uint32_t bus, uint32_t size)
{
    b->physical = physical; b->bus = bus; b->size = size; b->used = 0; b->grants++;
}

static inline uint32_t wl_ring_space(const WlWave5Ring *b) { return b->size - b->used; }
static inline uint32_t wl_ring_rd(const WlWave5Ring *b) { return b->bus; }
static inline uint32_t wl_ring_wr(const WlWave5Ring *b) { return b->bus + b->used; }

/* Reserve the next bytes; returns 0 when the buffer is full. */
static inline uint32_t wl_ring_take(WlWave5Ring *b, uint32_t want, uint64_t *physical)
{
    uint32_t n = want < wl_ring_space(b) ? want : wl_ring_space(b);
    *physical = b->physical + b->used; b->used += n;
    return n;
}
#endif
