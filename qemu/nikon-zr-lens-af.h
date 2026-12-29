/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Synthetic Nikon Z-mount AF lens model for nikon-zr-lab (opt-in via zr-lens-af=on).
 *
 * Implements Z-mount protocol type 2 (cmd 0x0010 byte 9 bit 7 = 0) with full
 * 258-byte 0x0020 / 24-byte 0x0120 status packets and a virtual focus motor
 * (current position, target position, moving/in-position state) so C2.00
 * accepts AF-S/AF-C/AF-F instead of forcing MF via DSID 0x400300f == 0.
 */
#ifndef NIKON_ZR_LENS_AF_H
#define NIKON_ZR_LENS_AF_H

#include "qemu/osdep.h"
#include <math.h>

#define ZR_LENS_AF_TRACE 64u            /* a power of two */
#define ZR_LENS_AF_TRACE_NS 4000000     /* a quarter of a second in all */

typedef struct ZRLensAFState {
    int32_t focus_pos;      /* current focus encoder position */
    int32_t focus_target;   /* target focus encoder position */
    int32_t focus_min;      /* near limit */
    int32_t focus_max;      /* infinity limit */
    bool focus_moving;      /* true while stepping toward target */
    int64_t motor_ns;       /* virtual time up to which the motor has moved */
    struct { int64_t ns; int32_t pos; } trace[ZR_LENS_AF_TRACE];  /* where the motor was */
    unsigned trace_at;
    uint8_t focus_state;    /* motor status flags */
    uint16_t focal_mm_10;   /* focal length in 0.1mm units (e.g. 500 = 50mm) */
    uint16_t aperture;      /* current aperture, see ZR_LENS_AV */
    uint32_t drive_cmds;    /* count of received focus drive commands */
    uint32_t stream_recs;   /* count of 42-byte PDMA ch1 records produced */
    bool stream_active;     /* true once camera starts stream via cmd 0x0016 */
    uint64_t stream_rec_ns; /* virtual time of the latest stream record (ch10 capture) */
    /* lens-focus: focus distance scale reported to the body :
     * 0x0120 reply bytes 9..10 = number of distance steps N (field d+0xd,
     * AF obj +0x75c), 0x0020 / 0x0120 bytes 11..12 = current step 0..N-1 (field d+0xf, AF obj +0x764,
     * 0 = infinity). C2.00 0x40fc5d04 publishes 100 - 100*step/(N-1) in event
     * 0x04190014 -> prop 0x4000040b -> GUI 0xa035cd790+0x30b (MF distance bar). */
    uint16_t focus_steps;
    int64_t ring_total;     /* accumulated focus ring clicks (+ = towards infinity) */
    uint32_t ring_events;
    uint32_t drive_rel_cmds;
    bool mf_switch;         /* lens A/M switch in M (0x0020 byte 0xac bit 7) -> body forces MF */
    /* lens-focus: runtime reply overlays (zr-lens-af-overlay "CODE@OFF:HEX+...") */
    unsigned ovl_n;
    uint16_t ovl_code[16];
    uint16_t ovl_off[16];
    uint8_t ovl_len[16];
    uint8_t ovl_bytes[16][64];
} ZRLensAFState;

/* Default lens status replies. They are firmware data, so this source does not
 * contain them: they are read from the MAIN image the user passes as -kernel. */
#define ZR_LENS_MAIN_NAME 0x540538d     /* "NIKON" in C2.00 MAIN */
#define ZR_LENS_MAIN_P12  0x5405397
#define ZR_LENS_MAIN_P20  0x54053f5
#define ZR_LENS_MAIN_P120 0x54054f7

static struct {
    uint8_t p12[64], p20[256], p120[22];
} zr_lens_tables;

/*
 * Best focus correction of the 0x0020 reply (reply offsets): a constant in um
 * and its curve over the image height. Phase detection adds it to every zone.
 * The default table carries -7169 um, which the body clamps to 4 mm, so all
 * zones but the AF point looked far out of focus. The simulated picture is
 * equally sharp over the whole field, so this lens has nothing to correct.
 */
static inline void zr_lens_af_clear_correction(uint8_t p20[256])
{
    static const uint8_t range[][2] = {
        { 0x25, 2 },    /* constant */
        { 0x39, 12 },   /* further curve terms */
        { 0x45, 12 },   /* curve: r^2, r^4, r^6, sagittal and meridional */
        { 0x51, 4 },    /* terms linear in the position */
        { 0x57, 1 },    /* constant, other direction */
    };
    for (unsigned i = 0; i < sizeof(range) / sizeof(range[0]); i++) {
        memset(p20 + range[i][0] - 1, 0, range[i][1]);
    }
}

static inline bool zr_lens_af_load_tables(const char *main_path)
{
    uint8_t name[5];
    FILE *f = main_path ? fopen(main_path, "rb") : NULL;
    bool ok = f &&
        !fseek(f, ZR_LENS_MAIN_NAME, SEEK_SET) && fread(name, 5, 1, f) == 1 &&
        !memcmp(name, "NIKON", 5) &&
        !fseek(f, ZR_LENS_MAIN_P12, SEEK_SET) &&
        fread(zr_lens_tables.p12, sizeof(zr_lens_tables.p12), 1, f) == 1 &&
        !fseek(f, ZR_LENS_MAIN_P20, SEEK_SET) &&
        fread(zr_lens_tables.p20, sizeof(zr_lens_tables.p20), 1, f) == 1 &&
        !fseek(f, ZR_LENS_MAIN_P120, SEEK_SET) &&
        fread(zr_lens_tables.p120, sizeof(zr_lens_tables.p120), 1, f) == 1;
    if (f) {
        fclose(f);
    }
    zr_lens_tables.p20[0xab] = 0;       /* lens A/M switch in AF */
    zr_lens_tables.p20[0xdc] = 0x1e;    /* upper nibble: AF capable */
    zr_lens_af_clear_correction(zr_lens_tables.p20);
    return ok;
}

/* Apertures in the replies: Av in 1/192 EV plus 0x180, so 0x480 = f/4. The body
 * takes the open one from 0x0120 bytes 1..2, the smallest from bytes 3..4 and
 * the current one from 0x0020 bytes 9..10. The current one goes into the
 * brightness of the scene: a wrong value makes every exposure wrong. */
#define ZR_LENS_AV(av192) ((av192) + 0x180)
#define ZR_LENS_AV_F4 ZR_LENS_AV(4 * 192)

static inline uint16_t zr_lens_af_table_aperture(unsigned at, uint16_t fallback)
{
    uint16_t v = zr_lens_tables.p120[at] | zr_lens_tables.p120[at + 1] << 8;
    return v ? v : fallback;
}

static inline uint16_t zr_lens_af_open_aperture(void)
{
    return zr_lens_af_table_aperture(0, ZR_LENS_AV_F4);
}

static inline uint16_t zr_lens_af_smallest_aperture(void)
{
    return MAX(zr_lens_af_table_aperture(2, ZR_LENS_AV(6 * 192)), zr_lens_af_open_aperture());
}

/* Light through the current aperture, 1 = f/4. */
static inline double zr_lens_af_light(const ZRLensAFState *af)
{
    return af->aperture ? pow(2.0, (ZR_LENS_AV_F4 - (double)af->aperture) / 192) : 1;
}

/* Apply runtime overlays on top of a finished AF reply (reply[0] = 0x55). */
static inline void zr_lens_af_apply_overlay(ZRLensAFState *af, uint16_t cmd,
                                            uint8_t *reply, unsigned total_bytes)
{
    for (unsigned i = 0; i < af->ovl_n; i++) {
        if (af->ovl_code[i] != cmd) {
            continue;
        }
        for (unsigned k = 0; k < af->ovl_len[i]; k++) {
            unsigned o = af->ovl_off[i] + k;
            if (o >= 1 && o + 1 < total_bytes) {
                reply[o] = af->ovl_bytes[i][k];
            }
        }
    }
}

static inline void zr_lens_af_reset(ZRLensAFState *af)
{
    unsigned ovl_n = af->ovl_n;
    memset(af, 0, offsetof(ZRLensAFState, ovl_n));
    af->ovl_n = ovl_n;
    af->focus_min = 0x0144;
    af->focus_max = 0x047c;
    af->focus_pos = 0x0280;
    af->focus_target = af->focus_pos;
    af->focus_moving = false;
    af->focus_state = 0;
    af->focal_mm_10 = 700;
    af->aperture = zr_lens_af_open_aperture();
    af->drive_cmds = 0;
    af->focus_steps = 36;
}

/* Encoder position -> distance step (0 = infinity, N-1 = closest). */
static inline uint16_t zr_lens_af_focus_step(const ZRLensAFState *af)
{
    int32_t span = af->focus_max - af->focus_min;
    if (af->focus_steps < 2 || span <= 0) {
        return 0;
    }
    int32_t far = af->focus_max - af->focus_pos;
    far = MAX(0, MIN(far, span));
    return (uint16_t)((far * (af->focus_steps - 1) + span / 2) / span);
}

/* 0 = closest focus, 1000 = infinity */
static inline int zr_lens_af_focus_permille(const ZRLensAFState *af)
{
    int32_t span = af->focus_max - af->focus_min;
    if (span <= 0) {
        return 0;
    }
    return (int)(((int64_t)(af->focus_pos - af->focus_min) * 1000 + span / 2) / span);
}

static inline void zr_lens_af_set_pos(ZRLensAFState *af, int32_t pos)
{
    pos = MAX(af->focus_min, MIN(pos, af->focus_max));
    af->focus_pos = pos;
    af->focus_target = pos;
    af->focus_moving = false;
}

/* Manual focus ring (focus-by-wire inside the synthetic lens): one click moves
 * the encoder by 1/200 of the full travel, + = towards infinity. */
static inline void zr_lens_af_ring(ZRLensAFState *af, int clicks)
{
    int32_t span = af->focus_max - af->focus_min;
    int32_t step = MAX(1, span / 200);
    af->ring_total += clicks;
    af->ring_events++;
    zr_lens_af_set_pos(af, af->focus_pos + clicks * step);
}

static inline void zr_lens_af_put16(uint8_t *buf, unsigned len, unsigned off, uint16_t v)
{
    if (off + 1 < len) {
        buf[off] = v & 0xff;
        buf[off + 1] = (v >> 8) & 0xff;
    }
}

static inline void zr_lens_af_put32(uint8_t *buf, unsigned len, unsigned off, uint32_t v)
{
    if (off + 3 < len) {
        buf[off] = v & 0xff;
        buf[off + 1] = (v >> 8) & 0xff;
        buf[off + 2] = (v >> 16) & 0xff;
        buf[off + 3] = (v >> 24) & 0xff;
    }
}

/* Focus position at an earlier camera time. */
static inline int32_t zr_lens_af_pos_at(const ZRLensAFState *af, int64_t ns)
{
    unsigned i = 0;
    while (i < ZR_LENS_AF_TRACE - 1 && af->trace[(af->trace_at - 1 - i) % ZR_LENS_AF_TRACE].ns > ns) {
        i++;
    }
    unsigned a = (af->trace_at - 1 - i) % ZR_LENS_AF_TRACE;
    if (!i) {
        return af->focus_pos;
    }
    unsigned b = (a + 1) % ZR_LENS_AF_TRACE;
    int64_t span = af->trace[b].ns - af->trace[a].ns;
    return span <= 0 || ns <= af->trace[a].ns ? af->trace[a].pos :
        af->trace[a].pos + (int32_t)((af->trace[b].pos - af->trace[a].pos) * (ns - af->trace[a].ns) / span);
}

/* Focus motor: encoder units per millisecond of camera time. The full travel
 * takes 0.4 s. It moves with time, not with the number of status polls: the
 * firmware reads the position history from the telemetry stream. */
#define ZR_LENS_AF_UNITS_PER_MS 2

static inline void zr_lens_af_advance(ZRLensAFState *af, int64_t now_ns)
{
    int64_t units = (now_ns - af->motor_ns) * ZR_LENS_AF_UNITS_PER_MS / 1000000;
    if (!af->focus_moving || units < 0) {
        af->motor_ns = now_ns;
    } else {
        int32_t diff = af->focus_target - af->focus_pos;
        af->motor_ns += units * 1000000 / ZR_LENS_AF_UNITS_PER_MS;
        af->focus_pos += (int32_t)(diff > 0 ? MIN(units, diff) : MAX(-units, diff));
        af->focus_moving = af->focus_pos != af->focus_target;
    }
    /* The latest point follows the motor, the others keep a distance. */
    if (af->trace_at < 2 || af->trace[(af->trace_at - 1) % ZR_LENS_AF_TRACE].ns -
        af->trace[(af->trace_at - 2) % ZR_LENS_AF_TRACE].ns >= ZR_LENS_AF_TRACE_NS) {
        af->trace_at++;
    }
    af->trace[(af->trace_at - 1) % ZR_LENS_AF_TRACE].ns = now_ns;
    af->trace[(af->trace_at - 1) % ZR_LENS_AF_TRACE].pos = af->focus_pos;
}

/*
 * Build a synthetic Z-mount protocol-2 reply payload into reply[1 .. total_bytes-2].
 * reply[0] (0x55) and reply[total_bytes-1] (checksum) are handled by caller.
 * Returns true if this command was handled by the AF model.
 */
static inline bool zr_lens_af_build_reply(ZRLensAFState *af, uint16_t cmd,
                                          uint8_t *reply, unsigned total_bytes)
{
    if (total_bytes < 2) {
        return false;
    }
    switch (cmd) {
    case 0x001f:
        /* Wake / ping: 4 bytes total -> 55 00 00 ab */
        return true;

    case 0x0010: {
        /* Identity & capabilities (28 bytes total).
         * Byte 9 bit 7 = 0 selects Z-mount protocol type 2 (0x41297604).
         * Byte 10 = 1 advertises focus/AF support. */
        static const uint8_t p10[26] = {
            0x01, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x00,
            0x00, 0x01, 0x00, 0x00, 0x00, 0xf7, 0xb0, 0x32,
            0x01, 0x00, 0x25, 0x2a, 0x1a, 0x1a, 0x00, 0x00,
            0x00, 0x00,
        };
        memcpy(reply + 1, p10, MIN(sizeof(p10), total_bytes - 2));
        af->stream_active = false;
        return true;
    }

    case 0x0011: {
        /* Lens name & vendor string (74 bytes total). */
        const char *name = "NIKKOR Z 70-300mm f/4.5-5.6";
        if (total_bytes > 2) {
            size_t nlen = MIN(strlen(name), (size_t)(total_bytes - 2));
            memcpy(reply + 1, name, nlen);
        }
        if (total_bytes >= 71) {
            memcpy(reply + 65, "NIKON", 5);
        }
        return true;
    }

    case 0x0012: {
        /* Static lens optical/mechanical parameters (66 bytes total). */
        memcpy(reply + 1, zr_lens_tables.p12, MIN(sizeof(zr_lens_tables.p12), total_bytes - 2));
        return true;
    }

    case 0x0013:
    case 0x0015:
    case 0x0021:
    case 0x0051:
        /* Status OK (zeros) */
        return true;

    case 0x0016:
        if (total_bytes >= 4) {
            reply[1] = 0x57;
            reply[2] = 0x00;
        }
        af->stream_active = true;
        return true;

    case 0x0020: {
        /* Full Z-mount dynamic status (258 bytes total, fills buf 0xc & 0xd).
         * Key fields:
         *   [0x01..0x02]: status flags (0x0160 = ready/AF enabled)
         *   [0x11..0x18]: focus range / encoder limits (0x0144..0x047c)
         *   [0x1d..0x1e]: buf 0xc +0x1e -> DSID 0x400300f (AF capability != 0!)
         *   [0x63..0x100]: buf 0xd optical/AF drive tables & limits */
        memcpy(reply + 1, zr_lens_tables.p20, MIN(sizeof(zr_lens_tables.p20), total_bytes - 2));
        /* Bytes 9..10 current aperture, 11..12 current focus distance step. */
        zr_lens_af_put16(reply, total_bytes - 1, 0x09, af->aperture);
        zr_lens_af_put16(reply, total_bytes - 1, 0x0b, zr_lens_af_focus_step(af));
        if (af->mf_switch && total_bytes > 0xad) {
            reply[0xac] |= 0x80;
        }
        return true;
    }

    case 0x0120: {
        /* Fast Z-mount dynamic status (24 bytes total). */
        memcpy(reply + 1, zr_lens_tables.p120, MIN(sizeof(zr_lens_tables.p120), total_bytes - 2));
        /* Bytes 1..2 open aperture; the focus position is in the stream. */
        zr_lens_af_put16(reply, total_bytes - 1, 0x09, af->focus_steps);
        zr_lens_af_put16(reply, total_bytes - 1, 0x0b, zr_lens_af_focus_step(af));
        return true;
    }

    default:
        return false;
    }
}

/*
 * Process camera TX payload from DMA data phase for focus drive commands.
 */
static inline void zr_lens_af_on_tx(ZRLensAFState *af, uint16_t cmd,
                                    const uint8_t *tx, unsigned total_bytes)
{
    /* Log any non-poll command when ZR_LENS_VERBOSE is set */
    if (getenv("ZR_LENS_VERBOSE") &&
        cmd != 0x2870 && cmd != 0x0076 && cmd != 0x0120 && cmd != 0x0020) {
        fprintf(stderr, "ZR_LENS_AF tx cmd=0x%04x len=%u data=", cmd, total_bytes);
        unsigned show = MIN(total_bytes, 24u);
        for (unsigned i = 0; i < show; i++) {
            fprintf(stderr, "%02x", tx[i]);
        }
        fprintf(stderr, "\n");
    }

    /* Stop: 0x00e0 ends every AF run. */
    if (cmd == 0x00e0 || (cmd & 0x00ff) == 0x00a2) {
        af->focus_moving = false;
        af->focus_target = af->focus_pos;
    }
    if ((cmd & 0x00ff) == 0x00a1 || (cmd & 0x00ff) == 0x00a2 || (cmd & 0x00ff) == 0x00a3) {
        af->drive_cmds++;
    }
    /* Drives to an absolute encoder position (s32). 0x00c2 comes with every
     * phase measurement: bytes 1..2 speed (mostly 211, the unit is unknown and the
     * model ignores it; 0 = no drive, sent in live view and in MF),
     * bytes 3..6 position. 0x00e6 is one drive: bytes 1..4 position, byte 8 a
     * running number. */
    unsigned at = cmd == 0x00c2 && total_bytes >= 7 && (tx[1] || tx[2]) ? 3 : cmd == 0x00e6 ? 1 : 0;
    if (at && total_bytes >= at + 4) {
        int32_t pos = (int32_t)((uint32_t)tx[at] | ((uint32_t)tx[at + 1] << 8) |
                                ((uint32_t)tx[at + 2] << 16) | ((uint32_t)tx[at + 3] << 24));
        af->drive_cmds++;
        af->focus_target = MAX(af->focus_min, MIN(pos, af->focus_max));
        af->focus_moving = af->focus_target != af->focus_pos;
    }
    /* 0xNNa0 drives the aperture, bytes 1..2 = target. */
    if ((cmd & 0x00ff) == 0x00a0 && total_bytes >= 4 && (tx[1] || tx[2])) {
        uint16_t target = tx[1] | tx[2] << 8;
        af->aperture = MAX(zr_lens_af_open_aperture(), MIN(target, zr_lens_af_smallest_aperture()));
    }
    /* cmd 0x00c0 (builder C2.00 0x412998b8) starts a contrast scan. Heuristic:
     * move the encoder by the s32 in bytes 13..16. This is not what a lens does:
     * the value is a lens parameter (0x0020 reply, byte 0x75), bytes 1..4 carry a
     * position and 5..6 a speed. A contrast scan does not end in focus here. */
    if (cmd == 0x00c0 && total_bytes >= 17) {
        int32_t rel = (int32_t)((uint32_t)tx[13] | ((uint32_t)tx[14] << 8) |
                                ((uint32_t)tx[15] << 16) | ((uint32_t)tx[16] << 24));
        if (rel && rel > -0x10000 && rel < 0x10000) {
            af->drive_rel_cmds++;
            af->focus_target = MAX(af->focus_min, MIN(af->focus_pos + rel, af->focus_max));
            af->focus_moving = af->focus_target != af->focus_pos;
        }
    }
}

/*
 * Build one 42-byte (0x2a) Z-mount continuous lens telemetry record for PDMA ch 1.
 * Format verified in C2.00 0x41375b40..0x41375cc8:
 *   [0]    = 0x55
 *   [1]    = running record number; the history reader 0x412741d4 drops every
 *            record that does not follow the one before it (0x41274730)
 *   [2..5] = u32 LE focus encoder position
 *   [6]    = bit 3 set while the focus motor moves (0x41298148 -> 0x41007194),
 *            bit 2 set when it moves towards the far end (0x41298158 -> 0x40fed93c)
 *   [7]    = bits 0..1 end stop: 1 = at the far end, 2 = at the near end
 *            (0x412981b8). With 1 every subject plane beyond the current position
 *            counts as out of reach (0x4102c074) and AF-S gives up at once
 *   [41]   = checksum (-sum[0..40])
 */
static inline void zr_lens_af_build_stream_rec(ZRLensAFState *af, uint8_t rec[42])
{
    memset(rec, 0, 42);
    rec[0] = 0x55;
    rec[1] = (uint8_t)af->stream_recs;
    zr_lens_af_put32(rec, 42, 2, (uint32_t)af->focus_pos);
    rec[6] = !af->focus_moving ? 0 : af->focus_target > af->focus_pos ? 0x0c : 0x08;
    rec[7] = af->focus_pos >= af->focus_max ? 1 : af->focus_pos <= af->focus_min ? 2 : 0;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 41; i++) {
        sum += rec[i];
    }
    rec[41] = (uint8_t)(-sum);
    af->stream_recs++;
}

#endif /* NIKON_ZR_LENS_AF_H */
