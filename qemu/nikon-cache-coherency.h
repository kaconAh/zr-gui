/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon ZR / Z9 Scoped Cache Coherency & Memory Visibility Model
 *
 * Scoped strictly to relevant display framebuffers (Engine 1548 L0 color/alpha)
 * and DSP preview LUT buffers (17^3 grids + 192-byte headers) — never hooks
 * general guest RAM.
 *
 * Clearly distinguishes:
 *   - Observed events: RAM mutations between commits/submits, incomplete LUT
 *     headers (magic != 0x7340) during DSP read, partial-plane mutations.
 *   - Simulated non-coherent DMA assumptions (opt-in cache-coherency-strict):
 *     modeling uncleaned 64-byte ARM cache lines (DC CVAC/CIVAC + DSB SY)
 *     causing DMA to observe stale DRAM until cleaned/published.
 */
#ifndef NIKON_CACHE_COHERENCY_H
#define NIKON_CACHE_COHERENCY_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define NIKON_CACHE_LINE_SIZE   64u
#define NIKON_CACHE_MAX_REGIONS 16u
#define NIKON_CACHE_EVENT_CAP   64u

typedef enum NikonCacheRegionKind {
    CACHE_REGION_NONE = 0,
    CACHE_REGION_FB_COLOR = 1,
    CACHE_REGION_FB_ALPHA = 2,
    CACHE_REGION_LUT_GRID = 3,
} NikonCacheRegionKind;

enum {
    CACHE_EV_DMA_BEFORE_PUB      = 1u << 0, /* simulated: DMA read with uncleaned lines */
    CACHE_EV_PARTIAL_FB_PUB      = 1u << 1, /* simulated/observed: subset of FB lines dirty */
    CACHE_EV_LUT_REBUILD_RACE    = 1u << 2, /* observed/sim: LUT read while grid/header changing */
    CACHE_EV_LUT_HEADER_INVALID  = 1u << 3, /* observed: LUT slot header magic != 0x7340 */
    CACHE_EV_FB_MUTATED_NO_CLEAN = 1u << 4, /* observed: FB RAM changed without clean/commit */
};

typedef struct NikonCacheEvent {
    uint64_t seq;
    uint64_t addr;
    uint32_t kind;          /* NikonCacheRegionKind */
    uint32_t flags;         /* CACHE_EV_* */
    uint32_t dirty_lines;
    uint32_t total_lines;
    bool simulated;         /* false = observed FW/RAM event, true = simulated assumption */
} NikonCacheEvent;

typedef struct NikonCacheRegion {
    bool active;
    NikonCacheRegionKind kind;
    uint64_t base_addr;
    size_t size_bytes;
    uint32_t total_lines;
    uint8_t *published;     /* PoC/DRAM snapshot of last cleaned/published bytes */
    uint8_t *dirty_bits;    /* 1 bit per 64-byte cache line (optional explicit marks) */
    uint64_t last_clean_seq;
    uint64_t clean_ops;
    uint64_t dma_reads;
    uint32_t last_dirty_lines;
    bool ever_published;
} NikonCacheRegion;

typedef struct NikonCacheCoherencyState {
    bool enabled;           /* opt-in tracking (cache-coherency-model) */
    bool strict_dma;        /* opt-in experimental stale-DRAM simulation */

    NikonCacheRegion regions[NIKON_CACHE_MAX_REGIONS];
    uint64_t seq;

    /* Observed counters */
    uint64_t observed_dirty_lines_total;
    uint64_t observed_cpu_write_bursts;
    uint64_t observed_lut_header_invalid;
    uint64_t observed_lut_grid_mutations;
    uint64_t observed_fb_mutations_without_clean;

    /* Simulated / strict-model counters */
    uint64_t sim_dma_reads_before_pub;
    uint64_t sim_partial_fb_publications;
    uint64_t sim_lut_reads_while_rebuilding;
    uint64_t sim_stale_lines_served;
    uint64_t explicit_dc_cleans;
    uint64_t explicit_barriers;

    /* Bounded anomaly ring buffer */
    NikonCacheEvent events[NIKON_CACHE_EVENT_CAP];
    uint32_t event_head;
    uint32_t event_count;
} NikonCacheCoherencyState;

static inline void nikon_cache_free_regions(NikonCacheCoherencyState *st)
{
    for (unsigned i = 0; i < NIKON_CACHE_MAX_REGIONS; i++) {
        free(st->regions[i].published);
        free(st->regions[i].dirty_bits);
        memset(&st->regions[i], 0, sizeof(st->regions[i]));
    }
}

static inline void nikon_cache_reset(NikonCacheCoherencyState *st)
{
    bool en = st->enabled;
    bool strict = st->strict_dma;
    nikon_cache_free_regions(st);
    memset(st, 0, sizeof(*st));
    st->enabled = en;
    st->strict_dma = strict;
}

static inline void nikon_cache_record_event(NikonCacheCoherencyState *st,
                                            uint64_t addr,
                                            NikonCacheRegionKind kind,
                                            uint32_t flags,
                                            uint32_t dirty_lines,
                                            uint32_t total_lines,
                                            bool simulated)
{
    NikonCacheEvent *ev = &st->events[st->event_head];
    ev->seq = ++st->seq;
    ev->addr = addr;
    ev->kind = (uint32_t)kind;
    ev->flags = flags;
    ev->dirty_lines = dirty_lines;
    ev->total_lines = total_lines;
    ev->simulated = simulated;
    st->event_head = (st->event_head + 1u) % NIKON_CACHE_EVENT_CAP;
    if (st->event_count < NIKON_CACHE_EVENT_CAP) {
        st->event_count++;
    }
}

static inline NikonCacheRegion *nikon_cache_find_or_alloc(
    NikonCacheCoherencyState *st,
    NikonCacheRegionKind kind,
    uint64_t base_addr,
    size_t size_bytes)
{
    if (!size_bytes || size_bytes > (16u * 1024u * 1024u)) {
        return NULL;
    }
    int free_idx = -1;
    for (unsigned i = 0; i < NIKON_CACHE_MAX_REGIONS; i++) {
        NikonCacheRegion *r = &st->regions[i];
        if (r->active && r->kind == kind && r->base_addr == base_addr &&
            r->size_bytes == size_bytes) {
            return r;
        }
        if (!r->active && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx < 0) {
        /* Evict oldest region of same kind or slot 0 */
        free_idx = 0;
        for (unsigned i = 0; i < NIKON_CACHE_MAX_REGIONS; i++) {
            if (st->regions[i].kind == kind) {
                free_idx = (int)i;
                break;
            }
        }
        free(st->regions[free_idx].published);
        free(st->regions[free_idx].dirty_bits);
        memset(&st->regions[free_idx], 0, sizeof(st->regions[free_idx]));
    }
    NikonCacheRegion *r = &st->regions[free_idx];
    uint32_t lines = (uint32_t)((size_bytes + NIKON_CACHE_LINE_SIZE - 1u) /
                                NIKON_CACHE_LINE_SIZE);
    size_t bit_bytes = (lines + 7u) / 8u;
    r->published = (uint8_t *)calloc(1, size_bytes);
    r->dirty_bits = (uint8_t *)calloc(1, bit_bytes);
    if (!r->published || !r->dirty_bits) {
        free(r->published);
        free(r->dirty_bits);
        memset(r, 0, sizeof(*r));
        return NULL;
    }
    r->active = true;
    r->kind = kind;
    r->base_addr = base_addr;
    r->size_bytes = size_bytes;
    r->total_lines = lines;
    return r;
}

/* Record an explicit DC CVAC / DC CIVAC clean over [addr, addr + len).
 * If current_ram is provided it covers [addr, addr + len). Only the
 * intersecting bytes of each tracked region are published. */
static inline uint32_t nikon_cache_clean_range(NikonCacheCoherencyState *st,
                                               uint64_t addr,
                                               size_t len,
                                               const uint8_t *current_ram)
{
    if (!st->enabled || !len || len > UINT64_MAX - addr) {
        return 0;
    }
    st->explicit_dc_cleans++;
    uint32_t cleaned = 0;
    uint64_t end = addr + len;
    for (unsigned i = 0; i < NIKON_CACHE_MAX_REGIONS; i++) {
        NikonCacheRegion *r = &st->regions[i];
        if (!r->active) {
            continue;
        }
        uint64_t r_end = r->base_addr + r->size_bytes;
        if (end <= r->base_addr || addr >= r_end) {
            continue;
        }
        uint64_t ov_start = addr > r->base_addr ? addr : r->base_addr;
        uint64_t ov_end = end < r_end ? end : r_end;
        size_t off = (size_t)(ov_start - r->base_addr);
        size_t ov_len = (size_t)(ov_end - ov_start);
        uint32_t l0 = (uint32_t)(off / NIKON_CACHE_LINE_SIZE);
        uint32_t l1 = (uint32_t)((off + ov_len + NIKON_CACHE_LINE_SIZE - 1u) /
                                 NIKON_CACHE_LINE_SIZE);
        if (l1 > r->total_lines) {
            l1 = r->total_lines;
        }
        for (uint32_t l = l0; l < l1; l++) {
            r->dirty_bits[l >> 3] &= (uint8_t)~(1u << (l & 7u));
            cleaned++;
        }
        if (current_ram) {
            memcpy(r->published + off, current_ram + (ov_start - addr), ov_len);
        }
        r->clean_ops++;
        r->last_clean_seq = ++st->seq;
        r->ever_published = true;
    }
    return cleaned;
}

/* Record an explicit DMB / DSB memory barrier. */
static inline void nikon_cache_on_barrier(NikonCacheCoherencyState *st)
{
    if (st->enabled) {
        st->explicit_barriers++;
    }
}

/* Mark a full region as cleanly published (e.g. when firmware commits a bank
 * or completes a clean sequence). */
static inline void nikon_cache_publish_region(NikonCacheCoherencyState *st,
                                              NikonCacheRegionKind kind,
                                              uint64_t base_addr,
                                              const uint8_t *ram_buf,
                                              size_t size_bytes)
{
    if (!st->enabled || !ram_buf || !size_bytes) {
        return;
    }
    NikonCacheRegion *r = nikon_cache_find_or_alloc(st, kind, base_addr, size_bytes);
    if (!r) {
        return;
    }
    memcpy(r->published, ram_buf, size_bytes);
    memset(r->dirty_bits, 0, (r->total_lines + 7u) / 8u);
    r->clean_ops++;
    r->last_clean_seq = ++st->seq;
    r->ever_published = true;
    r->last_dirty_lines = 0;
}

/* Inspect a DMA read of a framebuffer (color or alpha) or LUT grid.
 *
 * ram_buf: bytes just read from guest RAM by DMA (size_bytes).
 * committed_since_last: true if firmware signaled a clean/commit before this DMA.
 * header_magic_ok: for LUT_GRID, true if slot header magic == 0x7340 (or unknown).
 *
 * In strict_dma mode (experimental), if uncleaned dirty lines exist and
 * !committed_since_last, stale published bytes are copied back into ram_buf
 * for those dirty lines to simulate non-coherent ARM DMA.
 *
 * Returns bitmask of CACHE_EV_* flags triggered on this DMA read.
 */
static inline uint32_t nikon_cache_on_dma_read(NikonCacheCoherencyState *st,
                                               NikonCacheRegionKind kind,
                                               uint64_t base_addr,
                                               uint8_t *ram_buf,
                                               size_t size_bytes,
                                               bool committed_since_last,
                                               bool header_magic_ok)
{
    if (!st->enabled || !ram_buf || !size_bytes) {
        return 0;
    }
    NikonCacheRegion *r = nikon_cache_find_or_alloc(st, kind, base_addr, size_bytes);
    if (!r) {
        return 0;
    }
    r->dma_reads++;

    uint32_t flags = 0;
    if (kind == CACHE_REGION_LUT_GRID && !header_magic_ok) {
        st->observed_lut_header_invalid++;
        flags |= CACHE_EV_LUT_HEADER_INVALID | CACHE_EV_LUT_REBUILD_RACE;
    }

    if (!r->ever_published) {
        /* First DMA read establishes baseline PoC snapshot. */
        memcpy(r->published, ram_buf, size_bytes);
        r->ever_published = true;
        r->last_dirty_lines = 0;
    }

    /* A repeated scan of identical planes is common with a stopped RAW
     * producer. A full byte comparison also catches a single changed byte. */
    if (memcmp(ram_buf, r->published, size_bytes) == 0) {
        if (r->last_dirty_lines) {
            memset(r->dirty_bits, 0, (r->total_lines + 7u) / 8u);
            r->last_dirty_lines = 0;
        }
        if (flags) {
            st->sim_lut_reads_while_rebuilding++;
            nikon_cache_record_event(st, base_addr, kind, flags, 0, r->total_lines, false);
        }
        return flags;
    }

    /* Compare guest RAM against published snapshot at 64-byte cache-line granularity */
    uint32_t dirty = 0;
    for (uint32_t l = 0; l < r->total_lines; l++) {
        size_t off = (size_t)l * NIKON_CACHE_LINE_SIZE;
        size_t n = size_bytes - off;
        if (n > NIKON_CACHE_LINE_SIZE) {
            n = NIKON_CACHE_LINE_SIZE;
        }
        if (memcmp(ram_buf + off, r->published + off, n) != 0) {
            dirty++;
            r->dirty_bits[l >> 3] |= (uint8_t)(1u << (l & 7u));
        } else {
            r->dirty_bits[l >> 3] &= (uint8_t)~(1u << (l & 7u));
        }
    }
    r->last_dirty_lines = dirty;

    if (dirty > 0) {
        st->observed_dirty_lines_total += dirty;
        st->observed_cpu_write_bursts++;

        if (committed_since_last) {
            /* Firmware properly committed/cleaned: promote new lines to PoC */
            memcpy(r->published, ram_buf, size_bytes);
            memset(r->dirty_bits, 0, (r->total_lines + 7u) / 8u);
            r->clean_ops++;
            r->last_clean_seq = ++st->seq;
        } else {
            /* Uncleaned CPU writes observed by DMA! */
            if (kind == CACHE_REGION_LUT_GRID) {
                st->observed_lut_grid_mutations++;
                if (dirty < r->total_lines || !header_magic_ok) {
                    flags |= CACHE_EV_LUT_REBUILD_RACE;
                }
            } else {
                st->observed_fb_mutations_without_clean++;
                flags |= CACHE_EV_FB_MUTATED_NO_CLEAN;
                if (dirty < r->total_lines) {
                    st->sim_partial_fb_publications++;
                    flags |= CACHE_EV_PARTIAL_FB_PUB;
                }
            }
            st->sim_dma_reads_before_pub++;
            flags |= CACHE_EV_DMA_BEFORE_PUB;

            if (st->strict_dma) {
                /* Experimental simulation: serve stale published DRAM lines to DMA
                 * instead of uncleaned CPU cache lines. */
                for (uint32_t l = 0; l < r->total_lines; l++) {
                    if (r->dirty_bits[l >> 3] & (1u << (l & 7u))) {
                        size_t off = (size_t)l * NIKON_CACHE_LINE_SIZE;
                        size_t n = size_bytes - off;
                        if (n > NIKON_CACHE_LINE_SIZE) {
                            n = NIKON_CACHE_LINE_SIZE;
                        }
                        memcpy(ram_buf + off, r->published + off, n);
                        st->sim_stale_lines_served++;
                    }
                }
            } else {
                /* Observe-only mode: keep behavior identical to QEMU coherent RAM,
                 * advance published snapshot so next frame detects fresh deltas. */
                memcpy(r->published, ram_buf, size_bytes);
                memset(r->dirty_bits, 0, (r->total_lines + 7u) / 8u);
            }

        }
    }
    if (flags) {
        /* One DMA can see both an invalid header and a mutated grid. */
        st->sim_lut_reads_while_rebuilding += !!(flags & CACHE_EV_LUT_REBUILD_RACE);
        nikon_cache_record_event(st, base_addr, kind, flags, dirty, r->total_lines,
                                 st->strict_dma && !committed_since_last);
    }

    return flags;
}

#endif /* NIKON_CACHE_COHERENCY_H */
