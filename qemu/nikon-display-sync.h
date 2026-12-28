/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon ZR / Z9 Engine 1548 Display Pipeline Synchronization & Strict Diagnostics
 *
 * Separates confirmed/observed register behavior from opt-in experimental
 * strict checks:
 *   - Passive/confirmed tracking: VSYNC ACK latency, missed ACKs, bank switches
 *     per VSYNC period, requested vs scanned bank divergence.
 *   - Opt-in strict model (engine1548-strict-display-model=true): active
 *     framebuffer overwrite detection (full and top/bottom half tearing/partial
 *     redraw), color/alpha plane desync, Y/UV plane desync, partial 64-bit
 *     address writes, uncommitted register changes, and bounded anomaly log.
 */
#ifndef NIKON_DISPLAY_SYNC_H
#define NIKON_DISPLAY_SYNC_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define NIKON_DISP_SYNC_EVENT_CAP 64u

/* Bitmask flags for synchronization anomalies */
enum {
    DISP_SYNC_ANOM_MULTI_BANK_SWITCH   = 1u << 0, /* >1 bank switch in 1 VSYNC */
    DISP_SYNC_ANOM_MISSED_ACK          = 1u << 1, /* previous VSYNC IRQ not ACKed */
    DISP_SYNC_ANOM_DELAYED_ACK         = 1u << 2, /* ACK latency > half VSYNC period */
    DISP_SYNC_ANOM_ACTIVE_FB_OVERWRITE = 1u << 3, /* CPU/GFX wrote to active scanned bank */
    DISP_SYNC_ANOM_PARTIAL_REDRAW      = 1u << 4, /* only top or bottom half of active FB changed */
    DISP_SYNC_ANOM_COLOR_ALPHA_DESYNC  = 1u << 5, /* color bank/content changed, alpha unchanged/stale */
    DISP_SYNC_ANOM_YUV_DESYNC          = 1u << 6, /* direct video Y updated without UV (or vice versa) */
    DISP_SYNC_ANOM_PARTIAL_ADDR        = 1u << 7, /* 64-bit addr low/high word written asymmetrically */
    DISP_SYNC_ANOM_UNCOMMITTED_L0      = 1u << 8, /* L0 geometry/addr changed without layer_request */
    DISP_SYNC_ANOM_UNCOMMITTED_L1      = 1u << 9, /* L1 geometry/addr changed without layer_request */
    DISP_SYNC_ANOM_GEOM_STRIDE_MISMATCH = 1u << 10, /* size/stride transient mismatch at scanout */
};

typedef struct NikonDispSyncEvent {
    uint64_t frame;
    uint64_t vsync_ns;
    uint32_t flags;
    uint32_t requested_bank;
    uint32_t scanned_bank;
    uint32_t bank_switches;
    uint64_t color_addr;
    uint64_t alpha_addr;
    uint64_t video_y;
    uint64_t video_uv;
} NikonDispSyncEvent;

typedef struct NikonDispSyncState {
    bool strict_model;

    /* Per-frame write tracking (reset each VSYNC scanout) */
    uint32_t bank_switches_in_frame;
    uint32_t last_requested_bank;
    bool bank_request_seen;

    /* Register dirty tracking since last layer commit / scanout */
    bool l0_dirty;
    bool l1_dirty;
    bool direct_dirty;
    uint8_t video_y_parts_written;  /* bit0=lo, bit1=hi */
    uint8_t video_uv_parts_written; /* bit0=lo, bit1=hi */
    uint8_t l0_color_parts_written[4];
    uint8_t l0_alpha_parts_written;
    bool l0_alpha_updated_in_frame;
    bool l0_color_updated_in_frame;

    /* VSYNC & ACK timing (observed HW/FW behavior) */
    uint64_t last_vsync_ns;
    uint64_t last_ack_ns;
    uint64_t last_ack_latency_ns;
    uint64_t max_ack_latency_ns;
    bool vsync_pending_unacked;

    /* Previous scanned-out frame snapshot for overwrite/tearing/desync checks */
    bool has_prev_scan;
    uint32_t prev_bank;
    uint64_t prev_color_addr;
    uint64_t prev_alpha_addr;
    uint64_t prev_video_y;
    uint64_t prev_video_uv;
    uint32_t prev_width;
    uint32_t prev_height;
    uint64_t prev_color_hash_top;
    uint64_t prev_color_hash_bot;
    uint64_t prev_alpha_hash_top;
    uint64_t prev_alpha_hash_bot;

    /* Cumulative counters */
    uint64_t total_scans;
    uint64_t multi_bank_switch_frames;
    uint64_t missed_ack_ticks;
    uint64_t delayed_ack_count;
    uint64_t active_fb_overwrites;
    uint64_t partial_redraw_frames;
    uint64_t color_alpha_desync_frames;
    uint64_t yuv_desync_frames;
    uint64_t partial_addr_frames;
    uint64_t uncommitted_l0_scans;
    uint64_t uncommitted_l1_scans;
    uint64_t geom_mismatch_scans;
    uint64_t total_anomalies;
    uint32_t last_frame_flags;

    /* Bounded ring buffer of recent anomaly events */
    NikonDispSyncEvent events[NIKON_DISP_SYNC_EVENT_CAP];
    uint32_t event_head;
    uint32_t event_count;
} NikonDispSyncState;

static inline void nikon_disp_sync_reset(NikonDispSyncState *st)
{
    bool keep_strict = st->strict_model;
    memset(st, 0, sizeof(*st));
    st->strict_model = keep_strict;
}

/* Fast sampled FNV-1a hash of a buffer half (step=16 bytes keeps overhead <50us
 * for a 1280x800 plane while catching virtually all OSD/framebuffer writes). */
static inline uint64_t nikon_disp_sync_hash_span(const uint8_t *buf, size_t len)
{
    uint64_t h = UINT64_C(14695981039346656037);
    if (!buf || !len) {
        return 0;
    }
    size_t step = len > 4096 ? 16u : 1u;
    for (size_t i = 0; i < len; i += step) {
        h ^= buf[i];
        h *= UINT64_C(1099511628211);
    }
    /* Always fold the last byte so tail writes are caught */
    h ^= buf[len - 1];
    h *= UINT64_C(1099511628211);
    return h;
}

static inline void nikon_disp_sync_record_event(NikonDispSyncState *st,
                                                uint64_t frame,
                                                uint64_t vsync_ns,
                                                uint32_t flags,
                                                uint32_t req_bank,
                                                uint32_t scan_bank,
                                                uint64_t color_addr,
                                                uint64_t alpha_addr,
                                                uint64_t video_y,
                                                uint64_t video_uv)
{
    if (!flags) {
        return;
    }
    NikonDispSyncEvent *ev = &st->events[st->event_head];
    ev->frame = frame;
    ev->vsync_ns = vsync_ns;
    ev->flags = flags;
    ev->requested_bank = req_bank;
    ev->scanned_bank = scan_bank;
    ev->bank_switches = st->bank_switches_in_frame;
    ev->color_addr = color_addr;
    ev->alpha_addr = alpha_addr;
    ev->video_y = video_y;
    ev->video_uv = video_uv;
    st->event_head = (st->event_head + 1u) % NIKON_DISP_SYNC_EVENT_CAP;
    if (st->event_count < NIKON_DISP_SYNC_EVENT_CAP) {
        st->event_count++;
    }
    st->total_anomalies++;
}

/* Called when firmware writes 0x15486214 (unit 1 L0 bank request). */
static inline void nikon_disp_sync_on_bank_request(NikonDispSyncState *st,
                                                   uint32_t new_bank)
{
    if (!st->bank_request_seen || new_bank != st->last_requested_bank) {
        st->bank_switches_in_frame++;
        st->last_requested_bank = new_bank;
        st->bank_request_seen = true;
    }
    st->l0_dirty = false;
}

/* Called when firmware writes 0x15486684 (L0) or 0x15487684 (L1) layer commit. */
static inline void nikon_disp_sync_on_layer_request(NikonDispSyncState *st,
                                                    unsigned lane)
{
    if (lane == 0) {
        st->l0_dirty = false;
    } else if (lane == 1) {
        st->l1_dirty = false;
    }
}

/* For retained engine1548 unit 1 fields only, excluding request strobes.
 * Both address words count as writes even when one is unchanged. Only a
 * value change creates a pending update. A repeat cannot clear one. */
static inline void nikon_disp_sync_on_reg_update(NikonDispSyncState *st,
                                                 unsigned off,
                                                 uint32_t previous,
                                                 uint32_t value)
{
    bool changed = previous != value;

    if (off == 0x210) {
        st->video_y_parts_written |= 1u;
        st->direct_dirty |= changed;
    } else if (off == 0x214) {
        st->video_y_parts_written |= 2u;
        st->direct_dirty |= changed;
    } else if (off == 0x230) {
        st->video_uv_parts_written |= 1u;
        st->direct_dirty |= changed;
    } else if (off == 0x234) {
        st->video_uv_parts_written |= 2u;
        st->direct_dirty |= changed;
    } else if (off == 0x200 || off == 0x208 || off == 0x250 ||
               off == 0x254 || off == 0x800) {
        st->direct_dirty |= changed;
    } else if (off >= 0x2440 && off <= 0x245c) {
        unsigned bank = (off - 0x2440) / 8u;
        unsigned hi = (off & 4u) ? 2u : 1u;
        if (bank < 4u) {
            st->l0_color_parts_written[bank] |= (uint8_t)hi;
        }
        st->l0_color_updated_in_frame = true;
        st->l0_dirty |= changed;
    } else if (off == 0x2500 || off == 0x2504) {
        st->l0_alpha_parts_written |= (off == 0x2504) ? 2u : 1u;
        st->l0_alpha_updated_in_frame = true;
        st->l0_dirty |= changed;
    } else if (off >= 0x2400 && off <= 0x2690) {
        st->l0_dirty |= changed;
    } else if ((off >= 0x3400 && off <= 0x3690) ||
               (off >= 0x3440 && off <= 0x345c)) {
        st->l1_dirty |= changed;
    }
}

/* Called at the start of engine1548_scanout_tick (before ORing new pending bits). */
static inline void nikon_disp_sync_on_vsync_start(NikonDispSyncState *st,
                                                  uint64_t now_ns,
                                                  uint32_t current_pending)
{
    if (st->vsync_pending_unacked && (current_pending & 0x10001u)) {
        st->missed_ack_ticks++;
    }
    st->last_vsync_ns = now_ns;
    st->vsync_pending_unacked = true;
}

/* Called when firmware writes 0x15485214 to ACK pending interrupts. */
static inline void nikon_disp_sync_on_ack(NikonDispSyncState *st,
                                          uint64_t now_ns,
                                          uint32_t remaining_pending,
                                          uint32_t scan_period_ns)
{
    st->last_ack_ns = now_ns;
    if (st->last_vsync_ns && now_ns >= st->last_vsync_ns) {
        uint64_t lat = now_ns - st->last_vsync_ns;
        st->last_ack_latency_ns = lat;
        if (lat > st->max_ack_latency_ns) {
            st->max_ack_latency_ns = lat;
        }
        if (scan_period_ns > 0 && lat > (uint64_t)scan_period_ns / 2u) {
            st->delayed_ack_count++;
        }
    }
    if ((remaining_pending & 0x10001u) == 0) {
        st->vsync_pending_unacked = false;
    }
}

/* Called during engine1548_scanout_fetch when a scanout fails geometry checks. */
static inline void nikon_disp_sync_on_scan_miss(NikonDispSyncState *st,
                                                uint64_t frame,
                                                uint64_t now_ns,
                                                uint32_t req_bank,
                                                uint32_t scan_bank)
{
    if (!st->strict_model) {
        return;
    }
    st->geom_mismatch_scans++;
    st->last_frame_flags = DISP_SYNC_ANOM_GEOM_STRIDE_MISMATCH;
    nikon_disp_sync_record_event(st, frame, now_ns,
                                 DISP_SYNC_ANOM_GEOM_STRIDE_MISMATCH,
                                 req_bank, scan_bank, 0, 0, 0, 0);
}

/* Called during engine1548_scanout_fetch after reading yyuv and aa planes. */
static inline uint32_t nikon_disp_sync_on_scanout(
    NikonDispSyncState *st,
    uint64_t frame,
    uint64_t now_ns,
    uint32_t req_bank,
    uint32_t scan_bank,
    uint64_t color_addr,
    uint64_t alpha_addr,
    uint32_t width,
    uint32_t height,
    const uint8_t *yyuv,
    size_t yyuv_bytes,
    const uint8_t *aa,
    size_t aa_bytes,
    bool has_video,
    uint64_t video_y,
    uint64_t video_uv,
    bool l1_active,
    uint32_t prev_pending_before_tick)
{
    uint32_t flags = 0;
    st->total_scans++;

    /* 1. Multi-bank switch within a single VSYNC period (observed FW check) */
    if (st->bank_switches_in_frame > 1u) {
        st->multi_bank_switch_frames++;
        flags |= DISP_SYNC_ANOM_MULTI_BANK_SWITCH;
    }

    /* 2. Previous VSYNC was never ACKed */
    if (st->has_prev_scan && (prev_pending_before_tick & 0x10001u)) {
        flags |= DISP_SYNC_ANOM_MISSED_ACK;
    }

    /* Strict opt-in checks (experimental model + framebuffer content hashes) */
    if (st->strict_model) {
        /* 3. Uncommitted register updates */
        if (st->l0_dirty) {
            st->uncommitted_l0_scans++;
            flags |= DISP_SYNC_ANOM_UNCOMMITTED_L0;
        }
        if (l1_active && st->l1_dirty) {
            st->uncommitted_l1_scans++;
            flags |= DISP_SYNC_ANOM_UNCOMMITTED_L1;
        }

        /* 4. Partial 64-bit address writes (only lo or only hi written) */
        bool partial_addr = false;
        if (st->video_y_parts_written == 1u || st->video_y_parts_written == 2u ||
            st->video_uv_parts_written == 1u || st->video_uv_parts_written == 2u ||
            st->l0_alpha_parts_written == 1u || st->l0_alpha_parts_written == 2u) {
            partial_addr = true;
        }
        for (unsigned b = 0; b < 4u; b++) {
            if (st->l0_color_parts_written[b] == 1u ||
                st->l0_color_parts_written[b] == 2u) {
                partial_addr = true;
            }
        }
        if (partial_addr) {
            st->partial_addr_frames++;
            flags |= DISP_SYNC_ANOM_PARTIAL_ADDR;
        }

        /* 5. Direct video Y/UV desynchronization */
        if (has_video) {
            bool y_written = st->video_y_parts_written != 0;
            bool uv_written = st->video_uv_parts_written != 0;
            if (y_written != uv_written) {
                st->yuv_desync_frames++;
                flags |= DISP_SYNC_ANOM_YUV_DESYNC;
            }
        }

        /* 6. Active framebuffer overwrite, partial redraw, and color/alpha desync */
        size_t c_half = yyuv_bytes / 2u;
        size_t a_half = aa_bytes / 2u;
        uint64_t ch_top = nikon_disp_sync_hash_span(yyuv, c_half);
        uint64_t ch_bot = nikon_disp_sync_hash_span(yyuv + c_half, yyuv_bytes - c_half);
        uint64_t ah_top = nikon_disp_sync_hash_span(aa, a_half);
        uint64_t ah_bot = nikon_disp_sync_hash_span(aa + a_half, aa_bytes - a_half);

        if (st->has_prev_scan && width == st->prev_width && height == st->prev_height) {
            bool top_c_changed = (ch_top != st->prev_color_hash_top);
            bool bot_c_changed = (ch_bot != st->prev_color_hash_bot);
            bool top_a_changed = (ah_top != st->prev_alpha_hash_top);
            bool bot_a_changed = (ah_bot != st->prev_alpha_hash_bot);
            bool any_c_changed = top_c_changed || bot_c_changed;
            bool any_a_changed = top_a_changed || bot_a_changed;

            if (color_addr == st->prev_color_addr &&
                scan_bank == st->prev_bank &&
                st->bank_switches_in_frame == 0u &&
                (any_c_changed || (alpha_addr == st->prev_alpha_addr && any_a_changed))) {
                /* CPU/GFX mutated the currently scanned-out framebuffer in place */
                st->active_fb_overwrites++;
                flags |= DISP_SYNC_ANOM_ACTIVE_FB_OVERWRITE;
                if ((top_c_changed != bot_c_changed) || (top_a_changed != bot_a_changed)) {
                    st->partial_redraw_frames++;
                    flags |= DISP_SYNC_ANOM_PARTIAL_REDRAW;
                }
            }

            /* Color bank switched or color plane address changed while alpha
             * address stayed the same and alpha content did not change despite
             * color content changing (potential stale alpha plane with new image). */
            if (scan_bank != st->prev_bank &&
                alpha_addr == st->prev_alpha_addr &&
                any_c_changed && !any_a_changed &&
                !st->l0_alpha_updated_in_frame) {
                st->color_alpha_desync_frames++;
                flags |= DISP_SYNC_ANOM_COLOR_ALPHA_DESYNC;
            }
        }

        st->prev_color_hash_top = ch_top;
        st->prev_color_hash_bot = ch_bot;
        st->prev_alpha_hash_top = ah_top;
        st->prev_alpha_hash_bot = ah_bot;
    }

    st->has_prev_scan = true;
    st->prev_bank = scan_bank;
    st->prev_color_addr = color_addr;
    st->prev_alpha_addr = alpha_addr;
    st->prev_video_y = video_y;
    st->prev_video_uv = video_uv;
    st->prev_width = width;
    st->prev_height = height;
    st->last_frame_flags = flags;

    if (flags) {
        nikon_disp_sync_record_event(st, frame, now_ns, flags,
                                     req_bank, scan_bank,
                                     color_addr, alpha_addr,
                                     video_y, video_uv);
    }

    /* Reset per-frame tracking for next VSYNC period */
    st->bank_switches_in_frame = 0;
    st->video_y_parts_written = 0;
    st->video_uv_parts_written = 0;
    memset(st->l0_color_parts_written, 0, sizeof(st->l0_color_parts_written));
    st->l0_alpha_parts_written = 0;
    st->l0_alpha_updated_in_frame = false;
    st->l0_color_updated_in_frame = false;
    st->direct_dirty = false;
    st->l0_dirty = false;
    st->l1_dirty = false;

    return flags;
}

#endif /* NIKON_DISPLAY_SYNC_H */
