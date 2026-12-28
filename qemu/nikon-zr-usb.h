/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon ZR USB logical attachment, inhibit, and power-delivery state model.
 *
 * CONFIRMED interface anchors:
 *   - SoC USB config RMW words (usb_soc_word): 0x17a00500, 0x17a00504,
 *     0x17a00600, 0x17a00604 (configuration retention only).
 *   - PHY6 static init words (usb_phy6_word): 0x17a60010, 0x17a60018,
 *     0x17a60020, 0x17a60028, 0x17a60038 (configuration retention only).
 *   - Connection busy interlock (C2.00 stock_fw_conn_busy 0x403aab60, bit 0):
 *     inhibits firmware update and factory reset.
 *   - USB-PD preference.
 *
 * OPT-IN EXPERIMENTAL logical session model (off by default, zr-usb-model=on):
 *   - Attach/detach transitions, data vs USB-PD vs concurrent data+PD modes,
 *     busy/inhibit flags (FW update inhibit, card lock inhibit, REC data lock).
 *
 * UNMODELLED (physical / HW ONLY):
 *   - DWC3 controller command/event rings, USB PHY link training/enumeration,
 *     MTP/PTP/UVC/MSC packet transport, and USB-PD CC1/CC2 electrical signaling
 *     or actual current/voltage flow.
 */
#ifndef NIKON_ZR_USB_H
#define NIKON_ZR_USB_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef enum ZrUsbMode {
    ZR_USB_MODE_NONE    = 0,
    ZR_USB_MODE_DATA    = 1, /* Logical MTP/PTP/streaming host session */
    ZR_USB_MODE_PD      = 2, /* External USB-PD power indication only */
    ZR_USB_MODE_DATA_PD = 3, /* Concurrent logical data + USB-PD */
} ZrUsbMode;

typedef enum ZrUsbResult {
    ZR_USB_OK = 0,
    ZR_USB_ERR_DISABLED = 1,
    ZR_USB_ERR_INVALID_MODE = 2,
    ZR_USB_ERR_REC_INHIBITED = 3,
} ZrUsbResult;

typedef struct ZrUsbState {
    bool enabled;             /* Opt-in experimental logical USB model */
    bool attached;            /* Logical cable/host attachment */
    ZrUsbMode mode;           /* Requested attach mode when attached */
    bool usb_pd_pref;         /* Stored USB-PD preference (default true) */
    bool recording_active;    /* Active REC inhibits USB data session takeover */
    bool explicit_busy;       /* Explicit host-injected busy/inhibit flag */
    bool explicit_card_lock;  /* Explicit host-injected card lock flag */

    /* Derived logical states */
    bool data_active;
    bool pd_active;
    bool fw_update_inhibit;
    bool card_lock_inhibit;
    bool conn_busy;           /* Logical equivalent of stock_fw_conn_busy() & 1 */
    bool rec_data_inhibited;

    /* Confirmed register write observation counters */
    uint64_t soc_init_writes;
    uint64_t phy6_init_writes;

    /* Transition counters */
    uint64_t attach_events;
    uint64_t detach_events;
    uint64_t inhibit_blocks;
    ZrUsbResult last_result;
} ZrUsbState;

static inline const char *zr_usb_mode_name(ZrUsbMode m)
{
    switch (m) {
    case ZR_USB_MODE_NONE:    return "none";
    case ZR_USB_MODE_DATA:    return "data";
    case ZR_USB_MODE_PD:      return "pd";
    case ZR_USB_MODE_DATA_PD: return "data_pd";
    default:                  return "invalid";
    }
}

static inline void zr_usb_recompute(ZrUsbState *st)
{
    bool wants_data = st->attached &&
        (st->mode == ZR_USB_MODE_DATA || st->mode == ZR_USB_MODE_DATA_PD);
    bool wants_pd = st->attached &&
        (st->mode == ZR_USB_MODE_PD || st->mode == ZR_USB_MODE_DATA_PD);

    if (wants_data && st->recording_active) {
        st->data_active = false;
        st->rec_data_inhibited = true;
    } else {
        st->data_active = wants_data;
        st->rec_data_inhibited = false;
    }

    st->pd_active = wants_pd && st->usb_pd_pref;
    st->card_lock_inhibit = st->data_active || st->explicit_card_lock;
    st->fw_update_inhibit = st->data_active || st->explicit_busy || st->explicit_card_lock;
    st->conn_busy = st->fw_update_inhibit || st->card_lock_inhibit;
}

static inline void zr_usb_init(ZrUsbState *st)
{
    memset(st, 0, sizeof(*st));
    st->usb_pd_pref = true;
    st->mode = ZR_USB_MODE_NONE;
    st->last_result = ZR_USB_OK;
}

static inline ZrUsbResult zr_usb_attach(ZrUsbState *st, ZrUsbMode mode)
{
    if (!st->enabled) {
        st->last_result = ZR_USB_ERR_DISABLED;
        return st->last_result;
    }
    if (mode != ZR_USB_MODE_DATA && mode != ZR_USB_MODE_PD &&
        mode != ZR_USB_MODE_DATA_PD) {
        st->last_result = ZR_USB_ERR_INVALID_MODE;
        return st->last_result;
    }
    if (!st->attached) {
        st->attach_events++;
    }
    st->attached = true;
    st->mode = mode;
    zr_usb_recompute(st);
    if (st->rec_data_inhibited) {
        st->inhibit_blocks++;
        st->last_result = ZR_USB_ERR_REC_INHIBITED;
        return st->last_result;
    }
    st->last_result = ZR_USB_OK;
    return st->last_result;
}

static inline ZrUsbResult zr_usb_detach(ZrUsbState *st)
{
    if (!st->enabled) {
        st->last_result = ZR_USB_ERR_DISABLED;
        return st->last_result;
    }
    if (st->attached) {
        st->detach_events++;
    }
    st->attached = false;
    st->mode = ZR_USB_MODE_NONE;
    zr_usb_recompute(st);
    st->last_result = ZR_USB_OK;
    return st->last_result;
}

static inline ZrUsbResult zr_usb_set_pd_pref(ZrUsbState *st, bool enabled)
{
    if (!st->enabled) {
        st->last_result = ZR_USB_ERR_DISABLED;
        return st->last_result;
    }
    st->usb_pd_pref = enabled;
    zr_usb_recompute(st);
    st->last_result = ZR_USB_OK;
    return st->last_result;
}

static inline ZrUsbResult zr_usb_set_inhibit(ZrUsbState *st, bool busy, bool card_lock)
{
    if (!st->enabled) {
        st->last_result = ZR_USB_ERR_DISABLED;
        return st->last_result;
    }
    st->explicit_busy = busy;
    st->explicit_card_lock = card_lock;
    zr_usb_recompute(st);
    if (st->conn_busy) {
        st->inhibit_blocks++;
    }
    st->last_result = ZR_USB_OK;
    return st->last_result;
}

static inline void zr_usb_set_recording(ZrUsbState *st, bool active)
{
    st->recording_active = active;
    zr_usb_recompute(st);
}

static inline size_t zr_usb_format_json(const ZrUsbState *st, char *buf, size_t cap)
{
    int n = snprintf(
        buf, cap,
        "{\"enabled\":%s,\"experimental\":true,"
        "\"attached\":%s,\"mode\":\"%s\",\"usb_pd_pref\":%s,"
        "\"data_active\":%s,\"pd_active\":%s,"
        "\"fw_update_inhibit\":%s,\"card_lock_inhibit\":%s,\"conn_busy\":%s,"
        "\"recording_active\":%s,\"rec_data_inhibited\":%s,"
        "\"soc_init_writes\":%llu,\"phy6_init_writes\":%llu,"
        "\"attach_events\":%llu,\"detach_events\":%llu,\"inhibit_blocks\":%llu,"
        "\"last_result\":%u,"
        "\"dwc3_packets_modeled\":false,\"phy_electrical_modeled\":false,\"usb_pd_bmc_modeled\":false}",
        st->enabled ? "true" : "false",
        st->attached ? "true" : "false",
        zr_usb_mode_name(st->mode),
        st->usb_pd_pref ? "true" : "false",
        st->data_active ? "true" : "false",
        st->pd_active ? "true" : "false",
        st->fw_update_inhibit ? "true" : "false",
        st->card_lock_inhibit ? "true" : "false",
        st->conn_busy ? "true" : "false",
        st->recording_active ? "true" : "false",
        st->rec_data_inhibited ? "true" : "false",
        (unsigned long long)st->soc_init_writes,
        (unsigned long long)st->phy6_init_writes,
        (unsigned long long)st->attach_events,
        (unsigned long long)st->detach_events,
        (unsigned long long)st->inhibit_blocks,
        (unsigned)st->last_result);
    return n > 0 ? (size_t)n : 0u;
}

#endif /* NIKON_ZR_USB_H */
