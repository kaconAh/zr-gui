/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon ZR HDMI interface state & opt-in synthetic sink model.
 *
 * CONFIRMED interface anchors (ZR C2.00):
 *   - 0xa040a4be0 (0x02001d67): HDMI resolution (0=Auto, 2=2160p, 3=1080p,
 *                               4=1080i, 5=720p, 6=576p, 7=480p; 1 and >7 invalid)
 *   - 0xa040a4be4 (0x02001d68): HDMI output range (0=Auto, 1=Limited, 2=Full)
 *   - 0xa040a4be8 (0x02001d69): HDMI output shooting info (0=Clean, 1=Mirror)
 *   - 0xa040a4bec (0x02001d6a): HDMI camera LCD mirror (0=Off, 1=On)
 *   - 0xa04097538 (0x06000f3c): HDMI external REC trigger (0=Off, 1=On)
 *   - 0xa04097518 (0x06000f34): Record TC / HDMI TC flag (never auto-mutated)
 *   - Active recording locks HDMI output/setting changes.
 *
 * OPT-IN EXPERIMENTAL synthetic sink model (off by default, zr-hdmi-model=on):
 *   - Hotplug attach/detach, synthetic EDID capability bitmask, unsupported
 *     mode rejection with Auto/highest-supported fallback, resolution changes,
 *     active-REC lock/detach reaction, and HDMI TC flag state tracking.
 *
 * UNMODELLED (physical / HW ONLY):
 *   - Physical HDMI transmitter MMIO, TMDS/FRL signaling, DDC/I2C EDID bus,
 *     electrical HPD pin, HDCP, and CEC wire frames.
 */
#ifndef NIKON_ZR_HDMI_H
#define NIKON_ZR_HDMI_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define ZR_HDMI_BASE_C200        0xa040a4be0ULL
#define ZR_HDMI_TRIGGER_C200     0xa04097538ULL
#define ZR_HDMI_TC_FLAG_C200     0xa04097518ULL

/* Confirmed C2.00 HDMI resolution codes (0x02001d67) */
enum {
    ZR_HDMI_RES_AUTO  = 0u,
    ZR_HDMI_RES_2160P = 2u,
    ZR_HDMI_RES_1080P = 3u,
    ZR_HDMI_RES_1080I = 4u,
    ZR_HDMI_RES_720P  = 5u,
    ZR_HDMI_RES_576P  = 6u,
    ZR_HDMI_RES_480P  = 7u,
};

#define ZR_HDMI_CAP_BIT(mode) (1u << (mode))
#define ZR_HDMI_CAP_VALID_MASK \
    (ZR_HDMI_CAP_BIT(ZR_HDMI_RES_2160P) | ZR_HDMI_CAP_BIT(ZR_HDMI_RES_1080P) | \
     ZR_HDMI_CAP_BIT(ZR_HDMI_RES_1080I) | ZR_HDMI_CAP_BIT(ZR_HDMI_RES_720P)  | \
     ZR_HDMI_CAP_BIT(ZR_HDMI_RES_576P)  | ZR_HDMI_CAP_BIT(ZR_HDMI_RES_480P))

#define ZR_HDMI_EDID_DEFAULT_4K \
    (ZR_HDMI_CAP_BIT(ZR_HDMI_RES_2160P) | ZR_HDMI_CAP_BIT(ZR_HDMI_RES_1080P) | \
     ZR_HDMI_CAP_BIT(ZR_HDMI_RES_720P)  | ZR_HDMI_CAP_BIT(ZR_HDMI_RES_480P))

#define ZR_HDMI_EDID_DEFAULT_1080P \
    (ZR_HDMI_CAP_BIT(ZR_HDMI_RES_1080P) | ZR_HDMI_CAP_BIT(ZR_HDMI_RES_720P) | \
     ZR_HDMI_CAP_BIT(ZR_HDMI_RES_480P))

typedef enum ZrHdmiResult {
    ZR_HDMI_OK = 0,
    ZR_HDMI_ERR_DISABLED = 1,
    ZR_HDMI_ERR_INVALID_MODE = 2,
    ZR_HDMI_ERR_UNSUPPORTED_FALLBACK = 3,
    ZR_HDMI_ERR_REC_LOCKED = 4,
    ZR_HDMI_ERR_NO_SINK = 5,
} ZrHdmiResult;

typedef struct ZrHdmiState {
    bool enabled;              /* Opt-in experimental sink model */
    bool attached;             /* Synthetic HPD state */
    bool recording_active;     /* Active REC lock state */
    bool detached_during_rec;  /* Hotplug loss observed during REC */
    bool attached_during_rec;  /* Hotplug attach observed during REC */
    bool fallback_active;      /* Requested explicit mode unsupported by EDID */

    uint32_t edid_caps_mask;   /* Bitmask of ZR_HDMI_CAP_BIT(2..7) */
    uint32_t requested_mode;   /* 0=Auto or 2..7 */
    uint32_t active_mode;      /* 0 when detached, else resolved 2..7 */
    uint32_t range;            /* 0=Auto, 1=Limited, 2=Full */
    uint32_t osd_info;         /* 0=Clean, 1=Mirror */
    uint32_t lcd_mirror;       /* 0=Off, 1=On */
    uint32_t rec_trigger;      /* 0=Off, 1=On (independent of display group) */
    uint32_t tc_flag;          /* 0=Off, 1=On (HDMI TC output flag) */

    uint64_t hotplug_events;
    uint64_t mode_changes;
    uint64_t unsupported_rejects;
    uint64_t rec_locked_rejects;
    ZrHdmiResult last_result;
} ZrHdmiState;

static inline bool zr_hdmi_res_valid(uint32_t mode)
{
    return mode == ZR_HDMI_RES_AUTO ||
           (mode >= ZR_HDMI_RES_2160P && mode <= ZR_HDMI_RES_480P);
}

static inline const char *zr_hdmi_res_name(uint32_t mode)
{
    switch (mode) {
    case ZR_HDMI_RES_AUTO:  return "auto";
    case ZR_HDMI_RES_2160P: return "2160p";
    case ZR_HDMI_RES_1080P: return "1080p";
    case ZR_HDMI_RES_1080I: return "1080i";
    case ZR_HDMI_RES_720P:  return "720p";
    case ZR_HDMI_RES_576P:  return "576p";
    case ZR_HDMI_RES_480P:  return "480p";
    default:                return "invalid";
    }
}

static inline uint32_t zr_hdmi_best_edid_mode(uint32_t caps_mask)
{
    uint32_t masked = caps_mask & ZR_HDMI_CAP_VALID_MASK;
    for (uint32_t m = ZR_HDMI_RES_2160P; m <= ZR_HDMI_RES_480P; m++) {
        if (masked & ZR_HDMI_CAP_BIT(m)) {
            return m;
        }
    }
    return ZR_HDMI_RES_AUTO;
}

static inline void zr_hdmi_init(ZrHdmiState *st)
{
    memset(st, 0, sizeof(*st));
    st->edid_caps_mask = ZR_HDMI_EDID_DEFAULT_4K;
    st->requested_mode = ZR_HDMI_RES_AUTO;
    st->lcd_mirror = 1u;
    st->last_result = ZR_HDMI_OK;
}

static inline ZrHdmiResult zr_hdmi_resolve_mode(ZrHdmiState *st)
{
    st->fallback_active = false;
    if (!st->attached) {
        st->active_mode = ZR_HDMI_RES_AUTO;
        return ZR_HDMI_OK;
    }
    uint32_t best = zr_hdmi_best_edid_mode(st->edid_caps_mask);
    if (best == ZR_HDMI_RES_AUTO) {
        st->active_mode = ZR_HDMI_RES_AUTO;
        st->unsupported_rejects++;
        st->fallback_active = true;
        return ZR_HDMI_ERR_UNSUPPORTED_FALLBACK;
    }
    if (st->requested_mode == ZR_HDMI_RES_AUTO) {
        if (st->active_mode != best) {
            st->active_mode = best;
            st->mode_changes++;
        }
        return ZR_HDMI_OK;
    }
    if ((st->edid_caps_mask & ZR_HDMI_CAP_BIT(st->requested_mode)) != 0u) {
        if (st->active_mode != st->requested_mode) {
            st->active_mode = st->requested_mode;
            st->mode_changes++;
        }
        return ZR_HDMI_OK;
    }
    /* Requested explicit mode is unsupported by synthetic EDID: reject and fall back. */
    st->unsupported_rejects++;
    st->fallback_active = true;
    if (st->active_mode != best) {
        st->active_mode = best;
        st->mode_changes++;
    }
    return ZR_HDMI_ERR_UNSUPPORTED_FALLBACK;
}

static inline ZrHdmiResult zr_hdmi_set_edid(ZrHdmiState *st, uint32_t caps_mask)
{
    if (!st->enabled) {
        st->last_result = ZR_HDMI_ERR_DISABLED;
        return st->last_result;
    }
    st->edid_caps_mask = caps_mask & ZR_HDMI_CAP_VALID_MASK;
    st->last_result = st->attached ? zr_hdmi_resolve_mode(st) : ZR_HDMI_OK;
    return st->last_result;
}

static inline ZrHdmiResult zr_hdmi_hotplug(ZrHdmiState *st, bool attach)
{
    if (!st->enabled) {
        st->last_result = ZR_HDMI_ERR_DISABLED;
        return st->last_result;
    }
    if (st->attached == attach) {
        st->last_result = ZR_HDMI_OK;
        return st->last_result;
    }
    st->attached = attach;
    st->hotplug_events++;
    if (!attach) {
        st->active_mode = ZR_HDMI_RES_AUTO;
        st->fallback_active = false;
        if (st->recording_active) {
            st->detached_during_rec = true;
        }
        st->last_result = ZR_HDMI_OK;
        return st->last_result;
    }
    if (st->recording_active) {
        st->attached_during_rec = true;
    }
    st->last_result = zr_hdmi_resolve_mode(st);
    return st->last_result;
}

static inline ZrHdmiResult zr_hdmi_set_mode(ZrHdmiState *st, uint32_t mode)
{
    if (!st->enabled) {
        st->last_result = ZR_HDMI_ERR_DISABLED;
        return st->last_result;
    }
    if (st->recording_active) {
        st->rec_locked_rejects++;
        st->last_result = ZR_HDMI_ERR_REC_LOCKED;
        return st->last_result;
    }
    if (!zr_hdmi_res_valid(mode)) {
        st->unsupported_rejects++;
        st->last_result = ZR_HDMI_ERR_INVALID_MODE;
        return st->last_result;
    }
    st->requested_mode = mode;
    if (!st->attached) {
        st->active_mode = ZR_HDMI_RES_AUTO;
        st->fallback_active = false;
        st->last_result = ZR_HDMI_ERR_NO_SINK;
        return st->last_result;
    }
    st->last_result = zr_hdmi_resolve_mode(st);
    return st->last_result;
}

static inline ZrHdmiResult zr_hdmi_set_display_opts(ZrHdmiState *st, uint32_t range,
                                                    uint32_t osd_info, uint32_t lcd_mirror)
{
    if (!st->enabled) {
        st->last_result = ZR_HDMI_ERR_DISABLED;
        return st->last_result;
    }
    if (st->recording_active) {
        st->rec_locked_rejects++;
        st->last_result = ZR_HDMI_ERR_REC_LOCKED;
        return st->last_result;
    }
    if (range > 2u || osd_info > 1u || lcd_mirror > 1u) {
        st->last_result = ZR_HDMI_ERR_INVALID_MODE;
        return st->last_result;
    }
    st->range = range;
    st->osd_info = osd_info;
    st->lcd_mirror = lcd_mirror;
    st->last_result = ZR_HDMI_OK;
    return st->last_result;
}

static inline ZrHdmiResult zr_hdmi_set_trigger(ZrHdmiState *st, uint32_t trigger)
{
    if (!st->enabled) {
        st->last_result = ZR_HDMI_ERR_DISABLED;
        return st->last_result;
    }
    if (st->recording_active) {
        st->rec_locked_rejects++;
        st->last_result = ZR_HDMI_ERR_REC_LOCKED;
        return st->last_result;
    }
    if (trigger > 1u) {
        st->last_result = ZR_HDMI_ERR_INVALID_MODE;
        return st->last_result;
    }
    st->rec_trigger = trigger;
    st->last_result = ZR_HDMI_OK;
    return st->last_result;
}

static inline ZrHdmiResult zr_hdmi_set_tc_flag(ZrHdmiState *st, uint32_t tc_flag)
{
    if (!st->enabled) {
        st->last_result = ZR_HDMI_ERR_DISABLED;
        return st->last_result;
    }
    if (st->recording_active) {
        st->rec_locked_rejects++;
        st->last_result = ZR_HDMI_ERR_REC_LOCKED;
        return st->last_result;
    }
    if (tc_flag > 1u) {
        st->last_result = ZR_HDMI_ERR_INVALID_MODE;
        return st->last_result;
    }
    st->tc_flag = tc_flag;
    st->last_result = ZR_HDMI_OK;
    return st->last_result;
}

static inline void zr_hdmi_set_recording(ZrHdmiState *st, bool active)
{
    st->recording_active = active;
    if (!active) {
        st->detached_during_rec = false;
        st->attached_during_rec = false;
    }
}

static inline bool zr_hdmi_tc_output_active(const ZrHdmiState *st)
{
    return st->enabled && st->attached && st->active_mode != ZR_HDMI_RES_AUTO &&
           st->tc_flag == 1u;
}

static inline bool zr_hdmi_rec_trigger_active(const ZrHdmiState *st)
{
    return st->enabled && st->attached && st->recording_active && st->rec_trigger == 1u;
}

static inline size_t zr_hdmi_format_json(const ZrHdmiState *st, char *buf, size_t cap)
{
    int n = snprintf(
        buf, cap,
        "{\"enabled\":%s,\"experimental\":true,"
        "\"attached\":%s,\"edid_caps_mask\":%u,"
        "\"requested_mode\":%u,\"requested_name\":\"%s\","
        "\"active_mode\":%u,\"active_name\":\"%s\","
        "\"fallback_active\":%s,\"range\":%u,\"osd_info\":%u,\"lcd_mirror\":%u,"
        "\"rec_trigger\":%u,\"rec_trigger_active\":%s,"
        "\"tc_flag\":%u,\"tc_output_active\":%s,"
        "\"recording_active\":%s,\"detached_during_rec\":%s,\"attached_during_rec\":%s,"
        "\"hotplug_events\":%llu,\"mode_changes\":%llu,"
        "\"unsupported_rejects\":%llu,\"rec_locked_rejects\":%llu,"
        "\"last_result\":%u,"
        "\"tmds_transport_modeled\":false,\"ddc_i2c_wire_modeled\":false,\"cec_hdcp_modeled\":false}",
        st->enabled ? "true" : "false",
        st->attached ? "true" : "false",
        st->edid_caps_mask,
        st->requested_mode, zr_hdmi_res_name(st->requested_mode),
        st->active_mode, zr_hdmi_res_name(st->active_mode),
        st->fallback_active ? "true" : "false",
        st->range, st->osd_info, st->lcd_mirror,
        st->rec_trigger, zr_hdmi_rec_trigger_active(st) ? "true" : "false",
        st->tc_flag, zr_hdmi_tc_output_active(st) ? "true" : "false",
        st->recording_active ? "true" : "false",
        st->detached_during_rec ? "true" : "false",
        st->attached_during_rec ? "true" : "false",
        (unsigned long long)st->hotplug_events,
        (unsigned long long)st->mode_changes,
        (unsigned long long)st->unsupported_rejects,
        (unsigned long long)st->rec_locked_rejects,
        (unsigned)st->last_result);
    return n > 0 ? (size_t)n : 0u;
}

#endif /* NIKON_ZR_HDMI_H */
