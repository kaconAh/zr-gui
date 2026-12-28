/* SPDX-License-Identifier: GPL-2.0-or-later
 * Synthetic Wi-Fi Linux-RPC / STA / Mesh peripheral model (OPT-IN EXPERIMENTAL).
 *
 * Interface boundary (ZR C2.00):
 *   Interface observations for C2.00:
 *     - Async event codes: 0x0403100b (PREPARE), 0x0403100c (RELEASE),
 *       0x04031011 (SCAN; status 15 = cancelled), 0x04031012 (JOIN; status 1 =
 *       auth failure), 0x04031013 (AUTO_IP/DHCP), 0x04031016 (CREATE_AP).
 *     - Scan snapshot row layout (40 B: ssid[33], channel, pad[2],
 *       mode u32; up to 50 rows).
 *     - IP readback buffer (12 B: +5 wireless signal 1..5, +6..+9 IPv4 octets,
 *       +10 CIDR prefix length 0..32).
 *     - Band preference (setting / 0x1e22): 0 = 2.4+5 GHz, 1 = 2.4 GHz,
 *       2 = 5 GHz.
 *
 *   OPT-IN EXPERIMENTAL (modeled here; OFF by default):
 *     - Synthetic STA async scan lifecycle, single-SSID multi-BSSID mesh with
 *       2.4/5 GHz band reporting, empty scan, scan cancellation, WPA auth
 *       failure and retry, DHCP lease/failure, and repeated entry with safe
 *       release/return to Live View.
 *
 *   UNMODELLED (requires physical camera capture or hardware):
 *     - BCM43455/CYW43455 SDIO registers and firmware download, 802.11 PHY/MAC
 *       frames, real WPA2/WPA3 4-way handshake cryptography, real DHCP/IP/TCP
 *       traffic, and uncaptured MCSO channel-1 binary argument layouts for STA
 *       scan/join/DHCP on the Linux co-processor.
 */
#ifndef NIKON_ZR_WIFI_SIM_H
#define NIKON_ZR_WIFI_SIM_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Confirmed C2.00 RTOS Wi-Fi async event IDs. */
#define ZR_WIFI_EV_PREPARE   0x0403100bu
#define ZR_WIFI_EV_RELEASE   0x0403100cu
#define ZR_WIFI_EV_SCAN      0x04031011u
#define ZR_WIFI_EV_JOIN      0x04031012u
#define ZR_WIFI_EV_AUTO_IP   0x04031013u
#define ZR_WIFI_EV_CREATE_AP 0x04031016u
#define ZR_WIFI_EV_AP_PEER   0x04030045u

#define ZR_WIFI_STATUS_OK        0u
#define ZR_WIFI_STATUS_AUTH_FAIL 1u
#define ZR_WIFI_STATUS_FAIL      2u
#define ZR_WIFI_STATUS_CANCELLED 15u

#define ZR_WIFI_MAX_APS    32u
#define ZR_WIFI_MAX_ROWS   50u
#define ZR_WIFI_MAX_EVENTS 16u

typedef enum ZrWifiBand {
    ZR_WIFI_BAND_BOTH = 0, /* 2.4 + 5 GHz (setting = 0) */
    ZR_WIFI_BAND_2G   = 1, /* 2.4 GHz, channels 1..14 */
    ZR_WIFI_BAND_5G   = 2, /* 5 GHz, channels 36..165 */
} ZrWifiBand;

typedef enum ZrWifiStep {
    ZR_WIFI_STEP_IDLE = 0,
    ZR_WIFI_STEP_PREP,
    ZR_WIFI_STEP_READY,
    ZR_WIFI_STEP_SCANNING,
    ZR_WIFI_STEP_SCANNED,
    ZR_WIFI_STEP_JOINING,
    ZR_WIFI_STEP_JOINED,
    ZR_WIFI_STEP_DHCP,
    ZR_WIFI_STEP_CONNECTED,
    ZR_WIFI_STEP_RELEASING,
} ZrWifiStep;

/* Exact C2.00 JoinRow55 binary layout (40 bytes). */
typedef struct ZrWifiScanRow {
    char ssid[33];
    uint8_t channel;
    uint8_t pad[2];
    uint32_t mode; /* 0 = open, 1..3 = encrypted */
} ZrWifiScanRow;

typedef struct ZrWifiScanMeta {
    uint8_t bssid[6];
    uint8_t band;    /* ZR_WIFI_BAND_2G or ZR_WIFI_BAND_5G */
    int8_t rssi_dbm; /* e.g. -45..-85 */
    uint8_t ap_index;
} ZrWifiScanMeta;

typedef struct ZrWifiScanResult {
    uint32_t count;
    ZrWifiScanRow rows[ZR_WIFI_MAX_ROWS];
    ZrWifiScanMeta meta[ZR_WIFI_MAX_ROWS];
    uint32_t band_2g_count;
    uint32_t band_5g_count;
    uint32_t unique_ssids;
} ZrWifiScanResult;

typedef struct ZrWifiApEntry {
    char ssid[33];
    uint8_t bssid[6];
    uint8_t channel;
    uint8_t band; /* ZR_WIFI_BAND_2G or ZR_WIFI_BAND_5G */
    int8_t rssi_dbm;
    uint32_t security_mode; /* 0 = open, 1..3 = WPA/WPA2/WPA3 */
    char psk[65];
    bool dhcp_ok;
    uint8_t lease_ip[4];
    uint8_t lease_prefix;
    uint8_t forced_auth_fails; /* remaining forced auth failures before allowing valid PSK */
} ZrWifiApEntry;

typedef struct ZrWifiPendingEvent {
    uint64_t due_ns;
    uint32_t generation;
    uint32_t event;
    uint32_t status;
    bool valid;
} ZrWifiPendingEvent;

typedef struct ZrWifiSimState {
    bool enabled;
    char preset[24];
    ZrWifiStep step;
    ZrWifiBand band_filter;
    uint32_t session_id;
    uint32_t generation;
    bool cancel_pending;
    int joined_ap; /* -1 if none */

    /* Timing parameters (virtual ns) */
    uint64_t prep_delay_ns;
    uint64_t scan_delay_ns;
    uint64_t join_delay_ns;
    uint64_t dhcp_delay_ns;
    uint64_t release_delay_ns;

    /* Synthetic environment */
    ZrWifiApEntry aps[ZR_WIFI_MAX_APS];
    uint32_t ap_count;

    /* Snapshot & IP readback (C2.00 12-byte wireless IP record) */
    ZrWifiScanResult scan;
    uint8_t ip_record[12];

    /* Async event queue */
    ZrWifiPendingEvent events[ZR_WIFI_MAX_EVENTS];

    /* Counters */
    uint64_t entries;
    uint64_t lv_returns;
    uint64_t scans_started;
    uint64_t scans_completed;
    uint64_t scans_empty;
    uint64_t scans_cancelled;
    uint64_t joins_started;
    uint64_t joins_ok;
    uint64_t auth_failures;
    uint64_t dhcp_started;
    uint64_t dhcp_ok;
    uint64_t dhcp_failures;
    uint64_t releases_ok;
    uint64_t stale_events_dropped;
} ZrWifiSimState;

static inline uint8_t zr_wifi_channel_to_band(uint8_t channel)
{
    if (channel >= 1 && channel <= 14) {
        return ZR_WIFI_BAND_2G;
    }
    if (channel >= 36 && channel <= 165) {
        return ZR_WIFI_BAND_5G;
    }
    return 0;
}

static inline uint8_t zr_wifi_rssi_to_bars(int8_t rssi_dbm)
{
    if (rssi_dbm >= -50) {
        return 5;
    }
    if (rssi_dbm >= -60) {
        return 4;
    }
    if (rssi_dbm >= -70) {
        return 3;
    }
    if (rssi_dbm >= -80) {
        return 2;
    }
    return 1;
}

static inline bool zr_wifi_ip_record_valid(const uint8_t ip[12])
{
    return ip[5] >= 1 && ip[5] <= 5 && ip[6] != 0 && ip[6] != 127 &&
           ip[6] < 224 && ip[10] <= 32;
}

static inline void zr_wifi_sim_clear_events(ZrWifiSimState *st)
{
    memset(st->events, 0, sizeof(st->events));
}

static inline bool zr_wifi_sim_enqueue(ZrWifiSimState *st, uint64_t due_ns,
                                       uint32_t generation, uint32_t event,
                                       uint32_t status)
{
    for (uint32_t i = 0; i < ZR_WIFI_MAX_EVENTS; i++) {
        if (!st->events[i].valid) {
            st->events[i].due_ns = due_ns;
            st->events[i].generation = generation;
            st->events[i].event = event;
            st->events[i].status = status;
            st->events[i].valid = true;
            return true;
        }
    }
    return false;
}

static inline void zr_wifi_sim_init(ZrWifiSimState *st)
{
    memset(st, 0, sizeof(*st));
    st->enabled = false;
    snprintf(st->preset, sizeof(st->preset), "off");
    st->step = ZR_WIFI_STEP_IDLE;
    st->band_filter = ZR_WIFI_BAND_BOTH;
    st->joined_ap = -1;
    st->prep_delay_ns = 50000000ULL;    /* 50 ms */
    st->scan_delay_ns = 250000000ULL;   /* 250 ms */
    st->join_delay_ns = 200000000ULL;   /* 200 ms */
    st->dhcp_delay_ns = 150000000ULL;   /* 150 ms */
    st->release_delay_ns = 50000000ULL; /* 50 ms */
}

static inline void zr_wifi_sim_clear_aps(ZrWifiSimState *st)
{
    memset(st->aps, 0, sizeof(st->aps));
    st->ap_count = 0;
}

static inline bool zr_wifi_sim_add_ap(ZrWifiSimState *st, const char *ssid,
                                      const uint8_t bssid[6], uint8_t channel,
                                      int8_t rssi_dbm, uint32_t security_mode,
                                      const char *psk, bool dhcp_ok,
                                      const uint8_t lease_ip[4],
                                      uint8_t lease_prefix,
                                      uint8_t forced_auth_fails)
{
    uint8_t band = zr_wifi_channel_to_band(channel);
    if (!st || !ssid || !*ssid || strlen(ssid) > 32 || !band ||
        security_mode > 3 || st->ap_count >= ZR_WIFI_MAX_APS) {
        return false;
    }
    ZrWifiApEntry *e = &st->aps[st->ap_count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->ssid, sizeof(e->ssid), "%s", ssid);
    if (bssid) {
        memcpy(e->bssid, bssid, 6);
    }
    e->channel = channel;
    e->band = band;
    e->rssi_dbm = rssi_dbm;
    e->security_mode = security_mode;
    if (psk && security_mode) {
        snprintf(e->psk, sizeof(e->psk), "%s", psk);
    }
    e->dhcp_ok = dhcp_ok;
    if (lease_ip) {
        memcpy(e->lease_ip, lease_ip, 4);
    }
    e->lease_prefix = lease_prefix ? lease_prefix : 24;
    e->forced_auth_fails = forced_auth_fails;
    return true;
}

static inline bool zr_wifi_sim_load_preset(ZrWifiSimState *st, const char *name)
{
    if (!st || !name) {
        return false;
    }
    zr_wifi_sim_clear_aps(st);
    zr_wifi_sim_clear_events(st);
    memset(&st->scan, 0, sizeof(st->scan));
    memset(st->ip_record, 0, sizeof(st->ip_record));
    st->step = ZR_WIFI_STEP_IDLE;
    st->cancel_pending = false;
    st->joined_ap = -1;

    if (!strcmp(name, "off")) {
        st->enabled = false;
        snprintf(st->preset, sizeof(st->preset), "off");
        return true;
    }
    if (!strcmp(name, "mesh")) {
        static const uint8_t b1[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x01 };
        static const uint8_t b2[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x02 };
        static const uint8_t b3[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x03 };
        static const uint8_t b4[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01 };
        static const uint8_t b5[6] = { 0x02, 0xde, 0xad, 0xbe, 0xef, 0x05 };
        static const uint8_t ip1[4] = { 192, 168, 50, 101 };
        static const uint8_t ip2[4] = { 192, 168, 50, 102 };
        static const uint8_t ip3[4] = { 192, 168, 50, 103 };
        static const uint8_t ip4[4] = { 10, 0, 0, 42 };
        /* Single-SSID mesh across 2.4 GHz (ch 6) and 5 GHz (ch 36, ch 149) */
        zr_wifi_sim_add_ap(st, "StudioMesh", b1, 6, -58, 2, "mesh-pass-2026",
                           true, ip1, 24, 0);
        zr_wifi_sim_add_ap(st, "StudioMesh", b2, 36, -46, 2, "mesh-pass-2026",
                           true, ip2, 24, 0);
        zr_wifi_sim_add_ap(st, "StudioMesh", b3, 149, -64, 2, "mesh-pass-2026",
                           true, ip3, 24, 0);
        /* Open 2.4 GHz AP and DHCP-fail 5 GHz AP for fault testing */
        zr_wifi_sim_add_ap(st, "GuestOpen", b4, 11, -72, 0, "",
                           true, ip4, 24, 0);
        zr_wifi_sim_add_ap(st, "NoDhcp5G", b5, 44, -52, 2, "nodhcp-pass",
                           false, NULL, 24, 0);
        st->enabled = true;
        snprintf(st->preset, sizeof(st->preset), "mesh");
        return true;
    }
    if (!strcmp(name, "empty")) {
        st->enabled = true;
        snprintf(st->preset, sizeof(st->preset), "empty");
        return true;
    }
    if (!strcmp(name, "auth-fail")) {
        static const uint8_t b1[6] = { 0x02, 0x55, 0x66, 0x77, 0x88, 0x01 };
        static const uint8_t ip1[4] = { 192, 168, 60, 20 };
        zr_wifi_sim_add_ap(st, "AuthLab", b1, 36, -50, 2, "correct-key-123",
                           true, ip1, 24, 1);
        st->enabled = true;
        snprintf(st->preset, sizeof(st->preset), "auth-fail");
        return true;
    }
    if (!strcmp(name, "dhcp-fail")) {
        static const uint8_t b1[6] = { 0x02, 0x77, 0x88, 0x99, 0xaa, 0x01 };
        zr_wifi_sim_add_ap(st, "DhcpFailNet", b1, 1, -55, 2, "dhcp-key-123",
                           false, NULL, 24, 0);
        st->enabled = true;
        snprintf(st->preset, sizeof(st->preset), "dhcp-fail");
        return true;
    }
    return false;
}

static inline void zr_wifi_sim_populate_scan(ZrWifiSimState *st)
{
    memset(&st->scan, 0, sizeof(st->scan));
    for (uint32_t i = 0; i < st->ap_count && st->scan.count < ZR_WIFI_MAX_ROWS; i++) {
        const ZrWifiApEntry *ap = &st->aps[i];
        if (st->band_filter == ZR_WIFI_BAND_2G && ap->band != ZR_WIFI_BAND_2G) {
            continue;
        }
        if (st->band_filter == ZR_WIFI_BAND_5G && ap->band != ZR_WIFI_BAND_5G) {
            continue;
        }
        uint32_t idx = st->scan.count++;
        ZrWifiScanRow *r = &st->scan.rows[idx];
        ZrWifiScanMeta *m = &st->scan.meta[idx];
        snprintf(r->ssid, sizeof(r->ssid), "%s", ap->ssid);
        r->channel = ap->channel;
        r->mode = ap->security_mode;
        memcpy(m->bssid, ap->bssid, 6);
        m->band = ap->band;
        m->rssi_dbm = ap->rssi_dbm;
        m->ap_index = (uint8_t)i;
        if (ap->band == ZR_WIFI_BAND_2G) {
            st->scan.band_2g_count++;
        } else if (ap->band == ZR_WIFI_BAND_5G) {
            st->scan.band_5g_count++;
        }
        bool seen = false;
        for (uint32_t j = 0; j < idx; j++) {
            if (!strcmp(st->scan.rows[j].ssid, r->ssid)) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            st->scan.unique_ssids++;
        }
    }
}

static inline bool zr_wifi_sim_prepare(ZrWifiSimState *st, uint64_t now_ns)
{
    if (!st || !st->enabled || st->step != ZR_WIFI_STEP_IDLE) {
        return false;
    }
    st->session_id = ++st->generation;
    st->entries++;
    st->cancel_pending = false;
    st->joined_ap = -1;
    memset(st->ip_record, 0, sizeof(st->ip_record));
    st->step = ZR_WIFI_STEP_PREP;
    return zr_wifi_sim_enqueue(st, now_ns + st->prep_delay_ns,
                               st->generation, ZR_WIFI_EV_PREPARE,
                               ZR_WIFI_STATUS_OK);
}

static inline bool zr_wifi_sim_start_scan(ZrWifiSimState *st,
                                          ZrWifiBand band_filter,
                                          uint64_t now_ns)
{
    if (!st || !st->enabled ||
        (st->step != ZR_WIFI_STEP_READY && st->step != ZR_WIFI_STEP_SCANNED)) {
        return false;
    }
    st->generation++;
    st->band_filter = band_filter;
    st->cancel_pending = false;
    memset(&st->scan, 0, sizeof(st->scan));
    st->step = ZR_WIFI_STEP_SCANNING;
    st->scans_started++;
    return zr_wifi_sim_enqueue(st, now_ns + st->scan_delay_ns,
                               st->generation, ZR_WIFI_EV_SCAN,
                               ZR_WIFI_STATUS_OK);
}

static inline bool zr_wifi_sim_cancel_scan(ZrWifiSimState *st, uint64_t now_ns)
{
    if (!st || !st->enabled || st->step != ZR_WIFI_STEP_SCANNING ||
        st->cancel_pending) {
        return false;
    }
    st->cancel_pending = true;
    /* Invalidate pending normal scan completion for this generation and post
     * C2.00 cancelled status (15). */
    for (uint32_t i = 0; i < ZR_WIFI_MAX_EVENTS; i++) {
        if (st->events[i].valid && st->events[i].event == ZR_WIFI_EV_SCAN &&
            st->events[i].generation == st->generation) {
            st->events[i].valid = false;
        }
    }
    return zr_wifi_sim_enqueue(st, now_ns + 10000000ULL, st->generation,
                               ZR_WIFI_EV_SCAN, ZR_WIFI_STATUS_CANCELLED);
}

static inline bool zr_wifi_sim_start_join(ZrWifiSimState *st,
                                          uint32_t row_index, const char *psk,
                                          size_t psk_len, uint64_t now_ns)
{
    if (!st || !st->enabled || st->step != ZR_WIFI_STEP_SCANNED ||
        row_index >= st->scan.count) {
        return false;
    }
    uint8_t ap_idx = st->scan.meta[row_index].ap_index;
    if (ap_idx >= st->ap_count) {
        return false;
    }
    ZrWifiApEntry *ap = &st->aps[ap_idx];
    st->step = ZR_WIFI_STEP_JOINING;
    st->joins_started++;
    uint32_t status = ZR_WIFI_STATUS_OK;
    if (ap->forced_auth_fails > 0) {
        ap->forced_auth_fails--;
        status = ZR_WIFI_STATUS_AUTH_FAIL;
    } else if (ap->security_mode > 0) {
        if (!psk || psk_len != strlen(ap->psk) ||
            memcmp(psk, ap->psk, psk_len) != 0) {
            status = ZR_WIFI_STATUS_AUTH_FAIL;
        }
    } else if (psk_len != 0) {
        status = ZR_WIFI_STATUS_AUTH_FAIL;
    }
    st->joined_ap = (status == ZR_WIFI_STATUS_OK) ? (int)ap_idx : -1;
    return zr_wifi_sim_enqueue(st, now_ns + st->join_delay_ns, st->generation,
                               ZR_WIFI_EV_JOIN, status);
}

static inline bool zr_wifi_sim_start_dhcp(ZrWifiSimState *st, uint64_t now_ns)
{
    if (!st || !st->enabled || st->step != ZR_WIFI_STEP_JOINED ||
        st->joined_ap < 0 || (uint32_t)st->joined_ap >= st->ap_count) {
        return false;
    }
    const ZrWifiApEntry *ap = &st->aps[st->joined_ap];
    st->step = ZR_WIFI_STEP_DHCP;
    st->dhcp_started++;
    uint32_t status = ap->dhcp_ok ? ZR_WIFI_STATUS_OK : ZR_WIFI_STATUS_FAIL;
    return zr_wifi_sim_enqueue(st, now_ns + st->dhcp_delay_ns, st->generation,
                               ZR_WIFI_EV_AUTO_IP, status);
}

static inline bool zr_wifi_sim_release(ZrWifiSimState *st, uint64_t now_ns)
{
    if (!st || !st->enabled || st->step == ZR_WIFI_STEP_IDLE ||
        st->step == ZR_WIFI_STEP_RELEASING) {
        return false;
    }
    /* Drop any queued non-release events from the current generation. */
    for (uint32_t i = 0; i < ZR_WIFI_MAX_EVENTS; i++) {
        if (st->events[i].valid && st->events[i].event != ZR_WIFI_EV_RELEASE) {
            st->events[i].valid = false;
            st->stale_events_dropped++;
        }
    }
    st->step = ZR_WIFI_STEP_RELEASING;
    return zr_wifi_sim_enqueue(st, now_ns + st->release_delay_ns,
                               st->generation, ZR_WIFI_EV_RELEASE,
                               ZR_WIFI_STATUS_OK);
}

/* Advance virtual clock to now_ns and process at most one due async event.
 * Returns true if an event was delivered into *out_ev (when non-NULL). */
static inline bool zr_wifi_sim_step(ZrWifiSimState *st, uint64_t now_ns,
                                    ZrWifiPendingEvent *out_ev)
{
    int best = -1;
    for (uint32_t i = 0; i < ZR_WIFI_MAX_EVENTS; i++) {
        if (st->events[i].valid && st->events[i].due_ns <= now_ns) {
            if (best < 0 || st->events[i].due_ns < st->events[best].due_ns) {
                best = (int)i;
            }
        }
    }
    if (best < 0) {
        return false;
    }
    ZrWifiPendingEvent ev = st->events[best];
    st->events[best].valid = false;

    if (ev.generation != st->generation) {
        st->stale_events_dropped++;
        return false;
    }
    switch (ev.event) {
    case ZR_WIFI_EV_PREPARE:
        if (st->step == ZR_WIFI_STEP_PREP && ev.status == ZR_WIFI_STATUS_OK) {
            st->step = ZR_WIFI_STEP_READY;
        }
        break;
    case ZR_WIFI_EV_SCAN:
        if (st->step == ZR_WIFI_STEP_SCANNING) {
            if (ev.status == ZR_WIFI_STATUS_CANCELLED || st->cancel_pending) {
                st->cancel_pending = false;
                st->scans_cancelled++;
                st->step = ZR_WIFI_STEP_READY;
            } else if (ev.status == ZR_WIFI_STATUS_OK) {
                zr_wifi_sim_populate_scan(st);
                st->scans_completed++;
                if (st->scan.count == 0) {
                    st->scans_empty++;
                }
                st->step = ZR_WIFI_STEP_SCANNED;
            } else {
                st->step = ZR_WIFI_STEP_READY;
            }
        }
        break;
    case ZR_WIFI_EV_JOIN:
        if (st->step == ZR_WIFI_STEP_JOINING) {
            if (ev.status == ZR_WIFI_STATUS_OK) {
                st->joins_ok++;
                st->step = ZR_WIFI_STEP_JOINED;
            } else {
                st->auth_failures++;
                st->joined_ap = -1;
                /* Matches C2.00 405ff3d8: status 1 returns to list/password
                 * editor with bumped generation so stale retries are dropped. */
                st->generation++;
                st->step = ZR_WIFI_STEP_SCANNED;
            }
        }
        break;
    case ZR_WIFI_EV_AUTO_IP:
        if (st->step == ZR_WIFI_STEP_DHCP) {
            memset(st->ip_record, 0, sizeof(st->ip_record));
            if (ev.status == ZR_WIFI_STATUS_OK && st->joined_ap >= 0 &&
                (uint32_t)st->joined_ap < st->ap_count) {
                const ZrWifiApEntry *ap = &st->aps[st->joined_ap];
                st->ip_record[5] = zr_wifi_rssi_to_bars(ap->rssi_dbm);
                memcpy(st->ip_record + 6, ap->lease_ip, 4);
                st->ip_record[10] = ap->lease_prefix;
                st->dhcp_ok++;
                st->step = ZR_WIFI_STEP_CONNECTED;
            } else {
                st->dhcp_failures++;
                st->step = ZR_WIFI_STEP_READY;
            }
        }
        break;
    case ZR_WIFI_EV_RELEASE:
        if (st->step == ZR_WIFI_STEP_RELEASING) {
            memset(&st->scan, 0, sizeof(st->scan));
            memset(st->ip_record, 0, sizeof(st->ip_record));
            st->joined_ap = -1;
            st->cancel_pending = false;
            st->step = ZR_WIFI_STEP_IDLE;
            st->releases_ok++;
            st->lv_returns++;
        }
        break;
    default:
        break;
    }
    if (out_ev) {
        *out_ev = ev;
    }
    return true;
}

static inline bool zr_wifi_sim_read_ip(const ZrWifiSimState *st, uint8_t out12[12])
{
    if (!st || !out12 || st->step != ZR_WIFI_STEP_CONNECTED) {
        return false;
    }
    memcpy(out12, st->ip_record, 12);
    return zr_wifi_ip_record_valid(out12);
}

static inline const char *zr_wifi_step_name(ZrWifiStep step)
{
    switch (step) {
    case ZR_WIFI_STEP_IDLE:      return "idle";
    case ZR_WIFI_STEP_PREP:      return "prep";
    case ZR_WIFI_STEP_READY:     return "ready";
    case ZR_WIFI_STEP_SCANNING:  return "scanning";
    case ZR_WIFI_STEP_SCANNED:   return "scanned";
    case ZR_WIFI_STEP_JOINING:   return "joining";
    case ZR_WIFI_STEP_JOINED:    return "joined";
    case ZR_WIFI_STEP_DHCP:      return "dhcp";
    case ZR_WIFI_STEP_CONNECTED: return "connected";
    case ZR_WIFI_STEP_RELEASING: return "releasing";
    default:                     return "unknown";
    }
}

/* Parse QOM config string:
 *   "off" | "preset=mesh|empty|auth-fail|dhcp-fail[,band=both|2g|5g][,scan_ms=N][,join_ms=N][,dhcp_ms=N]"
 * "/" is also accepted as delimiter for QEMU machine options. */
static inline bool zr_wifi_sim_parse_config(ZrWifiSimState *st, const char *cfg)
{
    if (!st || !cfg || !*cfg) {
        return false;
    }
    if (!strcmp(cfg, "off")) {
        zr_wifi_sim_init(st);
        return true;
    }
    ZrWifiSimState tmp = *st;
    if (!tmp.prep_delay_ns) {
        zr_wifi_sim_init(&tmp);
    }
    char buf[256];
    if (strlen(cfg) >= sizeof(buf)) {
        return false;
    }
    snprintf(buf, sizeof(buf), "%s", cfg);
    char *p = buf;
    while (p && *p) {
        char *sep = p;
        while (*sep && *sep != ',' && *sep != '/') {
            sep++;
        }
        if (*sep) {
            *sep++ = '\0';
        } else {
            sep = NULL;
        }
        char *eq = strchr(p, '=');
        if (!eq) {
            if (!zr_wifi_sim_load_preset(&tmp, p)) {
                return false;
            }
        } else {
            *eq++ = '\0';
            if (!strcmp(p, "preset")) {
                if (!zr_wifi_sim_load_preset(&tmp, eq)) {
                    return false;
                }
            } else if (!strcmp(p, "band")) {
                if (!strcmp(eq, "both")) {
                    tmp.band_filter = ZR_WIFI_BAND_BOTH;
                } else if (!strcmp(eq, "2g")) {
                    tmp.band_filter = ZR_WIFI_BAND_2G;
                } else if (!strcmp(eq, "5g")) {
                    tmp.band_filter = ZR_WIFI_BAND_5G;
                } else {
                    return false;
                }
            } else if (!strcmp(p, "scan_ms")) {
                unsigned long v = strtoul(eq, NULL, 10);
                if (v > 30000) {
                    return false;
                }
                tmp.scan_delay_ns = (uint64_t)v * 1000000ULL;
            } else if (!strcmp(p, "join_ms")) {
                unsigned long v = strtoul(eq, NULL, 10);
                if (v > 30000) {
                    return false;
                }
                tmp.join_delay_ns = (uint64_t)v * 1000000ULL;
            } else if (!strcmp(p, "dhcp_ms")) {
                unsigned long v = strtoul(eq, NULL, 10);
                if (v > 30000) {
                    return false;
                }
                tmp.dhcp_delay_ns = (uint64_t)v * 1000000ULL;
            } else {
                return false;
            }
        }
        p = sep;
    }
    *st = tmp;
    return true;
}

static inline int zr_wifi_sim_format_state(const ZrWifiSimState *st,
                                           char *buf, size_t cap)
{
    const char *band = st->band_filter == ZR_WIFI_BAND_2G ? "2g" :
                       st->band_filter == ZR_WIFI_BAND_5G ? "5g" : "both";
    return snprintf(buf, cap,
        "{\"enabled\":%s,\"model_tier\":\"experimental-synthetic-rpc\","
        "\"preset\":\"%s\",\"step\":\"%s\",\"band\":\"%s\","
        "\"ap_count\":%u,\"scan_rows\":%u,\"scan_2g\":%u,\"scan_5g\":%u,"
        "\"unique_ssids\":%u,\"generation\":%u,\"entries\":%llu,"
        "\"lv_returns\":%llu,\"scans_completed\":%llu,\"scans_empty\":%llu,"
        "\"scans_cancelled\":%llu,\"joins_ok\":%llu,\"auth_failures\":%llu,"
        "\"dhcp_ok\":%llu,\"dhcp_failures\":%llu,"
        "\"ip\":\"%u.%u.%u.%u/%u\"}",
        st->enabled ? "true" : "false",
        st->preset,
        zr_wifi_step_name(st->step),
        band,
        st->ap_count,
        st->scan.count,
        st->scan.band_2g_count,
        st->scan.band_5g_count,
        st->scan.unique_ssids,
        st->generation,
        (unsigned long long)st->entries,
        (unsigned long long)st->lv_returns,
        (unsigned long long)st->scans_completed,
        (unsigned long long)st->scans_empty,
        (unsigned long long)st->scans_cancelled,
        (unsigned long long)st->joins_ok,
        (unsigned long long)st->auth_failures,
        (unsigned long long)st->dhcp_ok,
        (unsigned long long)st->dhcp_failures,
        st->ip_record[6], st->ip_record[7], st->ip_record[8], st->ip_record[9],
        st->ip_record[10]);
}

#endif /* NIKON_ZR_WIFI_SIM_H */
