/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon ZR / Z9 LUT, DSP & Preview Pipeline Generation Lifecycle Tracker
 *
 * Confirmed C2.00 firmware addresses:
 *   - FC55_SELECT = 0xa041e2210 (uint32: 0=Rec.709, 1..7=User, 8=EL Zone, 9=False Color)
 *   - FC55_ROUTE  = 0xa041e2214 (uint32: 0=OFF, 1=3D LUT active, 2=View Assist)
 *   - FC55_BANK(slot) = 0xa04199a10 + 0x7400 * slot (grid at +0xc0)
 *
 * Tracks per-buffer generations across RAW -> LV1 Y/UV -> DSP LUT request ->
 * DSP LUT completion -> Display scanout, and distinguishes legitimate LUT OFF
 * from real LUT misses, wrong-generation LUT applications, and stale LUTs
 * after setting changes.
 *
 * Two separate judgements are kept. The original counters (lut_*_scans,
 * lut_*_misses) describe whether a grid was bound to the scanned buffer.
 * lut_drawn_scans has the old meaning of lut_applied_scans: any bound grid.
 * lut_applied_scans now leaves out a neutral table nobody chose
 * (lut_neutral_scans) and a grid of an older picture in the same buffer
 * (lut_wrong_generation_scans). last_applied_* describes the drawn binding.
 * nikon_lut_lc_present() judges the PICTURE from the contents of the table
 * that was really used and compares it with the contents of the bank that
 * the settings ask for. The bank address is diagnostic only.
 */
#ifndef NIKON_LUT_LIFECYCLE_H
#define NIKON_LUT_LIFECYCLE_H

#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define NIKON_FW_FC55_SELECT_ADDR UINT64_C(0xa041e2210)
#define NIKON_FW_FC55_ROUTE_ADDR  UINT64_C(0xa041e2214)
#define NIKON_FW_FC55_BANK_BASE   UINT64_C(0xa04199a10)
#define NIKON_FW_FC55_BANK_STRIDE UINT64_C(0x7400)
#define NIKON_FW_FC55_GRID_OFF    UINT64_C(0xc0)

#define NIKON_LUT_SLOT_COUNT      16u  /* the ring of 12 LCD pictures and a changed window */
#define NIKON_LUT_EVENT_CAP       64u

enum {
    LUT_LC_ANOM_SUSPECTED_MISS       = 1u << 5, /* recent grid, no FW evidence */
    LUT_LC_ANOM_CONFIRMED_MISS       = 1u << 0, /* FC55_ROUTE==1 steady-state, no LUT applied */
    LUT_LC_ANOM_TRANSITION_MISS      = 1u << 1, /* missing LUT during 0->1 route transition */
    LUT_LC_ANOM_WRONG_GENERATION     = 1u << 2, /* LUT generation != current LV1 buffer gen */
    LUT_LC_ANOM_STALE_SETTING        = 1u << 3, /* applied LUT slot/hash != current FC55_SELECT */
    LUT_LC_ANOM_BEFORE_DSP_COMPLETE  = 1u << 4, /* scanout used LUT while DSP job still inflight */
    LUT_LC_REJECT_PENDING           = 1u << 6, /* blocked at scanout */
    LUT_LC_REJECT_GENERATION        = 1u << 7,
    LUT_LC_REJECT_SETTING           = 1u << 8,
    LUT_LC_TRANSITION_HELD          = 1u << 9,
    LUT_LC_ANOM_NEUTRAL_TABLE       = 1u << 10, /* route 1, pass ran, picture is Log */
};

/* What the pixels are, from table contents alone. */
typedef enum NikonLutPicture {
    LUT_PIC_UNKNOWN = 0,
    LUT_PIC_LOG     = 1,  /* no pass */
    LUT_PIC_NEUTRAL = 2,  /* pass with a table that returns its input */
    LUT_PIC_LUT     = 3,
    LUT_PIC_EL      = 4,
    LUT_PIC_FC      = 5,
    LUT_PIC_OTHER   = 6,  /* a table that is in no readable bank, or rows of both */
} NikonLutPicture;

typedef enum NikonLutVerdictKind {
    LUT_VERDICT_UNKNOWN = 0,
    LUT_VERDICT_OK      = 1,
    LUT_VERDICT_WRONG   = 2,
    LUT_VERDICT_HELD    = 3,  /* picture written before the last setting change */
} NikonLutVerdictKind;

/* Why the picture is wrong or not decidable. */
enum {
    LUT_WHY_NO_PASS       = 1u << 0,
    LUT_WHY_REJECTED      = 1u << 1,  /* a grid was bound but not used */
    LUT_WHY_NEUTRAL       = 1u << 2,
    LUT_WHY_OTHER_TABLE   = 1u << 3,
    LUT_WHY_BANK_INVALID  = 1u << 4,  /* the selected bank holds no table */
    LUT_WHY_EVICTED       = 1u << 5,  /* a job ran for this buffer, its slot was reused */
    LUT_WHY_NOT_OFF       = 1u << 6,  /* route 0, but a table is visible */
    LUT_WHY_NEVER_APPLIED = 1u << 7,  /* not right even once since the setting changed */
    LUT_WHY_PLAN_OFF      = 1u << 8,
    LUT_WHY_NV16          = 1u << 9,
    LUT_WHY_FW_UNKNOWN    = 1u << 10,
    LUT_WHY_BANK_UNREAD   = 1u << 11,
    LUT_WHY_NEAR_IDENTITY = 1u << 12, /* Log and the wanted table look alike */
    LUT_WHY_OVERWRITTEN   = 1u << 13, /* written again after the handover to the LCD */
    LUT_WHY_PARTIAL       = 1u << 14, /* only some rows went through the table */
    LUT_WHY_JOB_FAILED    = 1u << 15, /* the DSP refused or gave up, handed over anyway */
    LUT_WHY_JOB_MISSING   = 1u << 16, /* no job for this picture at all */
    LUT_WHY_OLDER_JOB     = 1u << 17, /* the scaler wrote the buffer again after its job */
    LUT_WHY_NO_RECORD     = 1u << 18, /* nobody knows who wrote the buffer last */
    LUT_WHY_DOUBLE_PASS   = 1u << 19, /* a second pass over an already converted picture */
};

enum {
    LUT_INC_LOSS             = 1u << 0, /* first wrong picture after a right one */
    LUT_INC_FLICKER          = 1u << 1, /* right -> wrong -> right, setting unchanged */
    LUT_INC_PERSISTENT_WRONG = 1u << 2,
    LUT_INC_SWITCH_FLASH     = 1u << 3, /* Log visible between two different tables */
    LUT_INC_REPEAT_STALE     = 1u << 4, /* an older buffer shown again */
    LUT_INC_PRODUCER_STALL   = 1u << 5, /* no new picture from the scaler */
    LUT_INC_INTENTIONAL      = 1u << 6, /* the requested picture changed */
    LUT_INC_LAG              = 1u << 7, /* warning: LUT jobs fell behind the scaler for good */
    LUT_INC_STALL_LOOP       = 1u << 8, /* the source stopped again and again, nobody touched the camera */
    LUT_INC_LCD_FROZEN       = 1u << 9, /* the source runs, the LCD keeps one picture */
    /* A picture error. Stalls and setting changes are facts, not errors. */
    LUT_INC_ERRORS = LUT_INC_LOSS | LUT_INC_FLICKER | LUT_INC_PERSISTENT_WRONG |
                     LUT_INC_SWITCH_FLASH | LUT_INC_REPEAT_STALE,
    /* Incidents whose events are worth keeping in the ring. */
    LUT_INC_RECORD = LUT_INC_ERRORS | LUT_INC_STALL_LOOP | LUT_INC_LCD_FROZEN | LUT_INC_LAG,
};

/* Largest 8-bit error at the nodes. A trilinear table is identity between
 * nodes if it is identity at them. Rounding of 12-bit Y/Cb/Cr gives <= 2.
 * Up to 8 a table is not neutral but too close to Log to be told apart. */
#define NIKON_LUT_NEUTRAL_MAX_DEV 2u
#define NIKON_LUT_NEAR_MAX_DEV    8u
#define NIKON_LUT_GRID_BYTES      (17u * 17u * 17u * 6u)
#define NIKON_LUT_BANK_COUNT      10u
#define NIKON_LUT_TABLE_CAP       16u
#define NIKON_LUT_PASS_CAP        64u  /* 400 ms at 119.88 pictures a second are 48 */
#define NIKON_LUT_WRITE_CAP       64u
#define NIKON_LUT_LAG_JOBS        16u /* no job of these was nearer: a lasting lag */
#define NIKON_LUT_LAG_GAP_NS      UINT64_C(1000000000) /* a restart of the producer */
/* Reporting limits of this detector, no property of the camera. */
#define NIKON_LUT_PERSISTENT_NS   UINT64_C(500000000)
#define NIKON_LUT_PERSISTENT_NEW  3u  /* different pictures, not repeated scans */
#define NIKON_LUT_PERSISTENT_HELD_NS UINT64_C(2000000000) /* even if it is one frozen picture */
#define NIKON_LUT_STALL_NS        UINT64_C(250000000)
#define NIKON_LUT_UNVERIFIED_NS   UINT64_C(500000000)
#define NIKON_LUT_INPUT_NS        UINT64_C(2000000000) /* a stall this soon after an input follows it */
#define NIKON_LUT_FLICKER_GAP_NS  UINT64_C(500000000) /* flickers closer than this are one series */
#define NIKON_LUT_LOOP_STALLS     2u  /* stalls in a row without an input */
#define NIKON_LUT_LOOP_GAP_NS     UINT64_C(10000000000) /* running this long ends the row */
#define NIKON_LUT_STALE_GAP_NS    UINT64_C(500000000) /* blank scans that do not hide an older buffer */

typedef struct NikonLutSlotMeta {
    uint64_t raw_gen;
    uint64_t lv1_write_gen;
    uint64_t dsp_req_seq;
    uint64_t grid_addr;
    uint64_t grid_hash;
    uint32_t fw_select_slot;
    uint32_t fw_route_mode;
    bool fw_valid;
    bool dsp_completed;
    uint16_t grid_deviation;    /* 0xffff = not measured */
    uint8_t picture;            /* NikonLutPicture at the time of the request */
} NikonLutSlotMeta;

typedef struct NikonLutBank {
    uint64_t hash;
    uint16_t deviation;
    bool read, valid;           /* memory was readable; header names a table */
} NikonLutBank;

typedef struct NikonLutPass {
    uint64_t gen, request;
    bool failed;
} NikonLutPass;

typedef struct NikonLutWrite {
    uint64_t y, uv, ns, number; /* number = writes of this scaler channel so far */
    uint32_t channel;
} NikonLutWrite;

/* A pause between two writes of the scaler. */
typedef struct NikonLutStall {
    uint64_t start_ns, length_ns;       /* length so far while open */
    uint64_t since_input_ns;            /* UINT64_MAX = no input so far */
    uint64_t period_ns;                 /* start to start of the stall before, 0 = first */
    uint32_t loop_run;                  /* stalls in a row without an input, 0 = after one */
    bool open;
} NikonLutStall;

typedef struct NikonLutScan {
    uint64_t scan, virtual_ns, raw_gen, lv1_gen, y, uv;
    int slot;                   /* grid used by the compositor, -1 = none */
    uint32_t rejected;
    bool nv16;
    bool fw_valid;
    uint32_t fw_route, fw_select;
    bool plan_known, plan_lut;  /* optional: the plan in use runs the pass */
    /* Optional: rows of slot's table in this picture. rows = 0 means all. */
    unsigned rows, rows_done;
    /* The DSP writes its result into RAM: ram_hash is the table that made
     * these rows, 0 for none, and slot does not matter. */
    bool in_ram;
    uint64_t ram_hash;
    uint64_t ram_before;        /* table of an earlier pass over the same picture, 0 = none */
    bool ram_unknown;           /* no record of the last write of this buffer */
} NikonLutScan;

typedef struct NikonLutVerdict {
    uint8_t picture, verdict;
    uint32_t why, incidents;
    uint64_t grid_hash, wanted_hash;
    uint64_t y, gen;            /* the buffer */
    uint64_t handover_age_ns;   /* time since it was given to the LCD */
    bool handover_known;        /* false: first scan of it, a lower bound */
    unsigned rows, rows_done;
} NikonLutVerdict;

typedef struct NikonLutLifecycleEvent {
    uint64_t scan_frame;
    uint64_t raw_gen;
    uint64_t lv1_gen;
    uint64_t lut_gen;
    uint64_t dsp_req_seq;
    uint32_t flags;
    uint32_t fw_route;
    uint32_t fw_select;
    uint32_t applied_select;
    int32_t slot;
} NikonLutLifecycleEvent;

typedef struct NikonLutLifecycleState {
    NikonLutSlotMeta slots[NIKON_LUT_SLOT_COUNT];

    /* Observed firmware LUT control state */
    bool fw_state_valid;
    bool fw_state_seen;
    bool strict;
    bool tables_off;                        /* detector off: do not measure tables */
    bool route_established;
    uint32_t last_fw_route;
    uint32_t last_fw_select;
    uint64_t last_scan;
    int32_t last_applied_slot;
    uint32_t last_applied_select;
    uint64_t last_applied_gen;
    uint64_t last_applied_dsp_req;
    uint64_t last_applied_grid_addr;
    uint64_t last_scanned_lv1_gen;
    uint64_t last_scanned_raw_gen;
    uint64_t last_applied_grid_hash;

    /* Counters */
    uint64_t total_video_scans;
    uint64_t lut_applied_scans;
    uint64_t lut_drawn_scans;               /* any grid */
    uint64_t lut_neutral_scans;             /* a neutral table that is no chosen bank */
    uint64_t lut_legitimate_off_scans;
    uint64_t lut_suspected_misses;
    uint64_t lut_unknown_scans;
    uint64_t lut_nv16_unmatched_scans;
    uint64_t lut_confirmed_misses;
    uint64_t lut_transition_misses;
    uint64_t lut_wrong_generation_scans;
    uint64_t lut_stale_setting_scans;
    uint64_t lut_before_dsp_complete_scans;
    uint64_t lut_pending_rejected_scans;
    uint64_t lut_generation_rejected_scans;
    uint64_t lut_setting_rejected_scans;
    uint64_t lut_transition_held_scans;
    uint64_t lut_untracked_scans;
    uint64_t route_transitions;
    uint64_t select_transitions;

    /* Judgement of the picture, nikon_lut_lc_present(). Not cleared by a
     * reset of the DSP bindings: a restart must not hide a lasting loss. */
    NikonLutBank banks[NIKON_LUT_BANK_COUNT];
    NikonLutPass passes[NIKON_LUT_PASS_CAP]; /* buffer generations with a job */
    uint32_t pass_head;
    NikonLutWrite writes[NIKON_LUT_WRITE_CAP];
    uint32_t write_head;
    uint64_t written[4];                    /* by scaler channel */
    struct {
        bool based, warned;                 /* warned: not yet in a verdict */
        uint32_t channel, jobs;
        uint64_t least, last_write_ns;
    } lag;
    /* Completion flags that came while the one before was still set. The LUT
     * step then takes both as one and stays behind. since_lag = bits merged
     * since the step was last level with the scaler. */
    uint32_t flags_merged_since_lag, last_flag_merged;
    uint64_t flag22_merges, flag26_merges, last_merge_ns;
    struct {
        uint64_t last_write_ns, input_ns, loop_start_ns;
        uint64_t running_ns;                /* no longer gap between writes since */
        bool seen, input_seen, counted, input_since_stall, pending, loop_pending;
    } source;
    NikonLutStall last_stall;
    uint64_t stalls_after_input, stalls_unprompted, stall_loops, stall_loop_run_max;
    uint64_t stall_ns_max, stall_ns_total, stall_loop_period_ns, lcd_frozen;
    /* How far a LUT job trails the scaler: pictures written since and time.
     * floor = the least of the last jobs, base = the first floor of this run. */
    uint64_t lag_frames, lag_frames_max, lag_ns, lag_ns_max;
    uint64_t lag_floor_frames, lag_base_frames, lag_growths, lag_untracked_jobs;
    struct {
        uint64_t hash;
        uint16_t deviation;
    } tables[NIKON_LUT_TABLE_CAP];          /* last different tables of jobs */
    uint32_t table_head;
    struct {
        bool seen, settled, had_table;      /* had_table: right once with this setting */
        bool route_used;                    /* right once since the route was set */
        bool change_from_table, log_in_change;
        uint32_t route, select;
        uint64_t hash;
        bool valid;
        uint64_t newest_gen, change_gen, changed_ns;
    } want;
    struct {
        bool open, from_right, persistent;
        uint64_t fresh, since_ns;
    } wrong;
    struct {
        bool gap_log, gap_unverified, gap_changed;
        uint64_t hash, since_ns;
    } table;                                /* last visible real table */
    struct {
        uint64_t y, uv, gen, raw, scans, since_ns, last_ns;
        bool seen, stalled;
    } buffer;
    struct {
        uint64_t y, uv, gen, ns;
        bool seen, known;
    } handover;                             /* buffer given to the LCD */
    uint64_t present_ns;
    NikonLutVerdict last_verdict, last_wrong;
    uint64_t picture_scans[7];
    uint64_t verdict_scans[4];
    uint64_t lut_neutral_table_scans;       /* route 1 and a neutral table drawn */
    uint64_t wrong_settled_scans, wrong_transition_scans;
    uint64_t wrong_run, wrong_run_max;      /* scans in the current / worst run */
    uint64_t wrong_ns, wrong_ns_max, wrong_ns_total;
    uint64_t wrong_runs, persistent_wrongs, persistent_ns_total;
    uint64_t last_flicker_ns, flicker_run, flicker_run_max, flicker_series;
    uint64_t flickers, lut_log_lut, lut_log_lut_unverified, switch_flashes;
    uint64_t wanted_changes, last_switch_ns, worst_switch_ns;
    uint64_t repeat_scans, repeat_run, repeat_run_max, repeat_ns, repeat_ns_max;
    uint64_t older_buffer_scans, producer_stalls;
    uint64_t lut_evicted_scans, lut_double_pass_submits, plan_off_scans;
    uint64_t overwritten_scans, partial_scans, double_pass_scans, job_failed_scans, job_missing_scans;
    uint64_t handover_age_ns_max;
    uint64_t first_wrong_scan, first_wrong_ns, last_wrong_scan;

    /* Bounded anomaly log */
    NikonLutLifecycleEvent events[NIKON_LUT_EVENT_CAP];
    uint32_t event_head;
    uint32_t event_count;
} NikonLutLifecycleState;

static inline uint64_t nikon_lut_hash_grid(const uint8_t *grid, size_t len)
{
    uint64_t h = UINT64_C(14695981039346656037);
    if (!grid || !len) {
        return 0;
    }
    /* A one-byte edit in any of the three 16-bit components matters.
     * This digest is diagnostic only. The pixel cache compares the bytes. */
    for (size_t i = 0; i < len; i++) {
        h ^= grid[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

/* Largest distance from identity over all nodes, in 8-bit steps rounded up.
 * Same decoding as the last lines of preview_apply(). */
static inline uint16_t nikon_lut_grid_deviation(const uint8_t *grid, size_t len)
{
    unsigned worst = 0;
    if (!grid || len < NIKON_LUT_GRID_BYTES) {
        return UINT16_MAX;
    }
    for (unsigned node = 0; node < 17 * 17 * 17; node++, grid += 6) {
        int y = grid[0] | grid[1] << 8;
        int u = (grid[2] | grid[3] << 8) - 2048, v = (grid[4] | grid[5] << 8) - 2048;
        int out[3] = {
            (256 * y + 359 * v + 2048) >> 12,
            (256 * y - 88 * u - 183 * v + 2048) >> 12,
            (256 * y + 454 * u + 2048) >> 12,
        };
        unsigned in[3] = { node % 17, node / 17 % 17, node / 289 };
        for (unsigned c = 0; c < 3; c++) {
            int o = out[c] < 0 ? 0 : out[c] > 255 ? 255 : out[c];
            int d = 16 * o - 255 * (int)in[c];
            unsigned e = (unsigned)((d < 0 ? -d : d) + 15) / 16;
            worst = e > worst ? e : worst;
        }
    }
    return (uint16_t)worst;
}

/* Contents of one of the firmware's banks. Call it for the selected bank
 * before nikon_lut_lc_on_dsp_submit() and before nikon_lut_lc_present(). The
 * other banks only give a foreign table its name, so they may be refreshed
 * less often. header_ok = the first word is 0x7340. */
static inline void nikon_lut_lc_observe_bank(NikonLutLifecycleState *lc, uint32_t bank,
                                             bool read, bool header_ok,
                                             const uint8_t *grid, size_t len)
{
    if (bank >= NIKON_LUT_BANK_COUNT) {
        return;
    }
    NikonLutBank *b = &lc->banks[bank];
    read = read && grid && len == NIKON_LUT_GRID_BYTES;
    uint64_t hash = read && header_ok ? nikon_lut_hash_grid(grid, len) : 0;
    if (!hash) {
        b->deviation = UINT16_MAX;
    } else if (!b->valid || b->hash != hash) {
        b->deviation = nikon_lut_grid_deviation(grid, len);
    }
    b->hash = hash;
    b->read = read;
    b->valid = hash != 0;
}

static inline uint8_t nikon_lut_lc_name_table(const NikonLutLifecycleState *lc,
                                              uint64_t hash, uint16_t deviation,
                                              uint32_t select)
{
    if (deviation == UINT16_MAX || !hash) {
        return LUT_PIC_UNKNOWN;
    }
    if (deviation <= NIKON_LUT_NEUTRAL_MAX_DEV) {
        return LUT_PIC_NEUTRAL;
    }
    for (unsigned i = 0; i <= NIKON_LUT_BANK_COUNT; i++) {
        unsigned bank = i ? i - 1 : select;     /* the selected one first */
        if (bank < NIKON_LUT_BANK_COUNT && lc->banks[bank].valid &&
            lc->banks[bank].hash == hash) {
            return bank == 8 ? LUT_PIC_EL : bank == 9 ? LUT_PIC_FC : LUT_PIC_LUT;
        }
    }
    return deviation <= NIKON_LUT_NEAR_MAX_DEV ? LUT_PIC_UNKNOWN : LUT_PIC_OTHER;
}

static inline void nikon_lut_lc_record(NikonLutLifecycleState *lc,
                                       uint64_t scan_frame,
                                       uint64_t raw_gen,
                                       uint64_t lv1_gen,
                                       uint64_t lut_gen,
                                       uint64_t dsp_req_seq,
                                       uint32_t flags,
                                       uint32_t fw_route,
                                       uint32_t fw_select,
                                       uint32_t applied_select,
                                       int32_t slot)
{
    if (!flags) {
        return;
    }
    NikonLutLifecycleEvent *ev = &lc->events[lc->event_head];
    ev->scan_frame = scan_frame;
    ev->raw_gen = raw_gen;
    ev->lv1_gen = lv1_gen;
    ev->lut_gen = lut_gen;
    ev->dsp_req_seq = dsp_req_seq;
    ev->flags = flags;
    ev->fw_route = fw_route;
    ev->fw_select = fw_select;
    ev->applied_select = applied_select;
    ev->slot = slot;
    lc->event_head = (lc->event_head + 1u) % NIKON_LUT_EVENT_CAP;
    if (lc->event_count < NIKON_LUT_EVENT_CAP) {
        lc->event_count++;
    }
}

/* Newest job of a buffer generation. */
static inline NikonLutPass *nikon_lut_lc_pass(NikonLutLifecycleState *lc, uint64_t gen)
{
    for (unsigned i = 1; gen && i <= NIKON_LUT_PASS_CAP; i++) {
        NikonLutPass *p = &lc->passes[(lc->pass_head - i) % NIKON_LUT_PASS_CAP];
        if (p->gen == gen) {
            return p;
        }
    }
    return NULL;
}

static inline uint16_t nikon_lut_lc_known_deviation(const NikonLutLifecycleState *lc,
                                                    uint64_t hash)
{
    for (unsigned i = 0; hash && i < NIKON_LUT_TABLE_CAP; i++) {
        if (lc->tables[i].hash == hash) {
            return lc->tables[i].deviation;
        }
    }
    return UINT16_MAX;
}

/* Called when DSP submits a preview LUT job into slot [0..3]. */
static inline void nikon_lut_lc_on_dsp_submit(NikonLutLifecycleState *lc,
                                              unsigned slot,
                                              uint64_t raw_gen,
                                              uint64_t lv1_write_gen,
                                              uint64_t dsp_req_seq,
                                              uint64_t grid_addr,
                                              const uint8_t *grid_data,
                                              size_t grid_bytes,
                                              bool fw_valid,
                                              uint32_t fw_route,
                                              uint32_t fw_select)
{
    if (slot >= NIKON_LUT_SLOT_COUNT) {
        return;
    }
    NikonLutSlotMeta *m = &lc->slots[slot];
    m->raw_gen = raw_gen;
    m->lv1_write_gen = lv1_write_gen;
    m->dsp_req_seq = dsp_req_seq;
    m->grid_addr = grid_addr;
    m->grid_hash = nikon_lut_hash_grid(grid_data, grid_bytes);
    m->fw_valid = fw_valid;
    m->fw_route_mode = fw_route;
    m->fw_select_slot = fw_select;
    m->dsp_completed = false;
    m->grid_deviation = lc->tables_off ? UINT16_MAX :
        nikon_lut_grid_deviation(grid_data, grid_bytes);
    m->picture = nikon_lut_lc_name_table(lc, m->grid_hash, m->grid_deviation,
                                         fw_valid ? fw_select : UINT32_MAX);
    if (!lc->tables_off && nikon_lut_lc_known_deviation(lc, m->grid_hash) == UINT16_MAX) {
        unsigned i = lc->table_head++ % NIKON_LUT_TABLE_CAP;
        lc->tables[i].hash = m->grid_hash;
        lc->tables[i].deviation = m->grid_deviation;
    }
    if (lv1_write_gen) {
        /* The job works in place. A second one for the same write would
         * apply a table to an already converted picture on the camera. */
        const NikonLutPass *before = nikon_lut_lc_pass(lc, lv1_write_gen);
        lc->lut_double_pass_submits += before && !before->failed &&
            before->request != dsp_req_seq;     /* read again when the DSP begins */
        lc->passes[lc->pass_head++ % NIKON_LUT_PASS_CAP] = (NikonLutPass) {
            .gen = lv1_write_gen, .request = dsp_req_seq,
        };
        if (lv1_write_gen > lc->want.newest_gen) {
            lc->want.newest_gen = lv1_write_gen;
        }
    }
}

/* The user did something: a key, the dial, a finger, a lens switch. It only
 * explains a stall, it never hides one. */
static inline void nikon_lut_lc_on_input(NikonLutLifecycleState *lc, uint64_t virtual_ns)
{
    lc->source.input_ns = virtual_ns;
    lc->source.input_seen = lc->source.input_since_stall = true;
}

/* Every scan and every write ask whether the source has stopped. Neither the
 * picture nor the firmware matters here, only the time without a write. */
static inline void nikon_lut_lc_check_source(NikonLutLifecycleState *lc, uint64_t now)
{
    NikonLutStall *t = &lc->last_stall;
    if (!lc->source.seen || now < lc->source.last_write_ns + NIKON_LUT_STALL_NS) {
        return;
    }
    if (!lc->source.counted) {
        uint64_t start = lc->source.last_write_ns;
        /* An input during the pause is no cause of it. */
        bool input = lc->source.input_seen && lc->source.input_ns <= start;
        bool before = lc->producer_stalls != 0;
        lc->source.counted = lc->source.pending = true;
        lc->producer_stalls++;
        *t = (NikonLutStall) {
            .start_ns = start, .open = true,
            .since_input_ns = input ? start - lc->source.input_ns : UINT64_MAX,
            .period_ns = before ? start - t->start_ns : 0,
            .loop_run = lc->source.input_since_stall ||
                start > t->start_ns + t->length_ns + NIKON_LUT_LOOP_GAP_NS ? 0 : t->loop_run,
        };
        if (t->since_input_ns <= NIKON_LUT_INPUT_NS) {
            t->loop_run = 0;
            lc->stalls_after_input++;
        } else {
            lc->stalls_unprompted++;
            if (!t->loop_run++) {
                lc->source.loop_start_ns = start;
            } else {
                lc->stall_loop_period_ns = (start - lc->source.loop_start_ns) / (t->loop_run - 1);
            }
            if (t->loop_run == NIKON_LUT_LOOP_STALLS) {
                lc->stall_loops++;
                lc->source.loop_pending = true;
            }
            if (t->loop_run > lc->stall_loop_run_max) {
                lc->stall_loop_run_max = t->loop_run;
            }
        }
        lc->source.input_since_stall = lc->source.input_seen && lc->source.input_ns > start;
    }
    lc->stall_ns_total += now - t->start_ns - t->length_ns;
    t->length_ns = now - t->start_ns;
    lc->stall_ns_max = t->length_ns > lc->stall_ns_max ? t->length_ns : lc->stall_ns_max;
}

/* The scaler finished a picture. channel 0..3 = its output, a LUT job is
 * compared with later writes of the same output only. Returns true when this
 * write ends a stall, last_stall then describes it. */
static inline bool nikon_lut_lc_on_lv1_write(NikonLutLifecycleState *lc, uint32_t channel,
                                             uint64_t y, uint64_t uv, uint64_t virtual_ns)
{
    if (channel < 4) {
        lc->writes[lc->write_head++ % NIKON_LUT_WRITE_CAP] = (NikonLutWrite) {
            .y = y, .uv = uv, .ns = virtual_ns, .number = ++lc->written[channel],
            .channel = channel,
        };
    }
    nikon_lut_lc_check_source(lc, virtual_ns);
    bool ended = lc->source.counted;
    lc->last_stall.open = lc->source.counted = false;
    if (!lc->source.seen || virtual_ns > lc->source.last_write_ns + NIKON_LUT_STALL_NS / 2) {
        lc->source.running_ns = virtual_ns;
    }
    lc->source.last_write_ns = virtual_ns;
    lc->source.seen = true;
    return ended;
}

/* pending = flag bits (1 << 22, 1 << 26) still set when the scaler completes
 * its next picture. */
static inline void nikon_lut_lc_on_flag_merge(NikonLutLifecycleState *lc, uint32_t pending,
                                              uint64_t virtual_ns)
{
    pending &= 1u << 22 | 1u << 26;
    if (pending) {
        lc->flag22_merges += pending >> 22 & 1;
        lc->flag26_merges += pending >> 26 & 1;
        lc->flags_merged_since_lag |= pending;
        lc->last_flag_merged = pending;
        lc->last_merge_ns = virtual_ns;
    }
}

/* A LUT job for this buffer was submitted. A constant lag is the normal
 * pipeline. One that grows and never shrinks ends with the scaler writing the
 * picture on the LCD, so it is reported before anything is visible. */
static inline void nikon_lut_lc_on_job_lag(NikonLutLifecycleState *lc, uint64_t y,
                                           uint64_t uv, uint64_t virtual_ns)
{
    const NikonLutWrite *w = NULL;
    for (unsigned i = 1; !w && i <= NIKON_LUT_WRITE_CAP; i++) {
        const NikonLutWrite *at = &lc->writes[(lc->write_head - i) % NIKON_LUT_WRITE_CAP];
        if (at->number && at->y == y && at->uv == uv) {
            w = at;
        }
    }
    if (!w) {
        lc->lag_untracked_jobs++;
        return;
    }
    lc->lag_frames = lc->written[w->channel] - w->number;
    lc->lag_ns = virtual_ns > w->ns ? virtual_ns - w->ns : 0;
    if (!lc->lag_frames) {
        lc->flags_merged_since_lag = 0;
    }
    lc->lag_frames_max = lc->lag_frames > lc->lag_frames_max ? lc->lag_frames : lc->lag_frames_max;
    lc->lag_ns_max = lc->lag_ns > lc->lag_ns_max ? lc->lag_ns : lc->lag_ns_max;
    if (w->channel != lc->lag.channel || w->ns > lc->lag.last_write_ns + NIKON_LUT_LAG_GAP_NS) {
        lc->lag.based = false;
        lc->lag.jobs = 0;
        lc->lag.channel = w->channel;
    }
    lc->lag.last_write_ns = w->ns;
    if (!lc->lag.jobs || lc->lag_frames < lc->lag.least) {
        lc->lag.least = lc->lag_frames;
    }
    if (++lc->lag.jobs < NIKON_LUT_LAG_JOBS) {
        return;
    }
    if (!lc->lag.based) {
        lc->lag_base_frames = lc->lag.least;
        lc->lag.based = true;
    } else if (lc->lag.least > lc->lag_floor_frames) {
        lc->lag_growths++;
        lc->lag.warned = true;
    }
    lc->lag_floor_frames = lc->lag.least;
    lc->lag.jobs = 0;
}

/* Only the timer of this descriptor can publish it. A reset or a new
 * submission to the slot invalidates an outstanding completion token. */
static inline bool nikon_lut_lc_on_dsp_complete(NikonLutLifecycleState *lc,
                                                unsigned slot, uint64_t request)
{
    if (slot >= NIKON_LUT_SLOT_COUNT || !request ||
        lc->slots[slot].dsp_req_seq != request || lc->slots[slot].dsp_completed) {
        return false;
    }
    lc->slots[slot].dsp_completed = true;
    return true;
}

/* The job ended without a converted picture. The firmware ignores the result
 * and hands the buffer to the LCD all the same (C2.00 4108bd64..4108bdcc). */
static inline void nikon_lut_lc_on_dsp_fail(NikonLutLifecycleState *lc, uint64_t request)
{
    for (unsigned i = 0; request && i < NIKON_LUT_PASS_CAP; i++) {
        if (lc->passes[i].request == request) {
            lc->passes[i].failed = true;
        }
    }
}

/* The firmware names this buffer as the next LCD picture. gen = its write
 * generation now. Without this call the first scan of an address counts. */
static inline void nikon_lut_lc_on_handover(NikonLutLifecycleState *lc, uint64_t y,
                                            uint64_t uv, uint64_t gen, uint64_t virtual_ns)
{
    lc->handover.y = y;
    lc->handover.uv = uv;
    lc->handover.gen = gen;
    lc->handover.ns = virtual_ns;
    lc->handover.seen = lc->handover.known = true;
}

static inline void nikon_lut_lc_blank(NikonLutLifecycleState *lc, uint64_t scan)
{
    lc->last_scan = scan;
    lc->last_applied_slot = -1;
    lc->last_applied_select = UINT32_MAX;
    lc->last_applied_gen = lc->last_applied_dsp_req = 0;
    lc->last_applied_grid_hash = lc->last_applied_grid_addr = 0;
    lc->last_scanned_lv1_gen = lc->last_scanned_raw_gen = 0;
    lc->fw_state_valid = false;
}

/* The LCD goes on, so the number of the last scan stays. */
static inline void nikon_lut_lc_reset_bindings(NikonLutLifecycleState *lc)
{
    memset(lc->slots, 0, sizeof(lc->slots));
    lc->route_established = lc->fw_state_seen = false;
    nikon_lut_lc_blank(lc, lc->last_scan);
}

/* The actual DMA address can still point at an earlier bank while a native
 * setting change is underway. Unknown grids have no provable bank number. */
static inline uint32_t nikon_lut_grid_slot(uint64_t grid)
{
    uint64_t off = grid - (NIKON_FW_FC55_BANK_BASE + NIKON_FW_FC55_GRID_OFF);
    return off < 10 * NIKON_FW_FC55_BANK_STRIDE && !(off % NIKON_FW_FC55_BANK_STRIDE)
        ? (uint32_t)(off / NIKON_FW_FC55_BANK_STRIDE) : UINT32_MAX;
}

static inline uint32_t nikon_lut_lc_check_binding(const NikonLutLifecycleState *lc,
                                                  unsigned slot, uint64_t request,
                                                  bool generation_matches,
                                                  bool fw_valid, uint32_t route,
                                                  uint32_t select)
{
    if (slot >= NIKON_LUT_SLOT_COUNT) {
        return LUT_LC_REJECT_GENERATION;
    }
    const NikonLutSlotMeta *m = &lc->slots[slot];
    uint32_t flags = 0;
    if (!request || request != m->dsp_req_seq || !generation_matches) {
        flags |= LUT_LC_REJECT_GENERATION;
    }
    if (!m->dsp_completed) {
        flags |= LUT_LC_REJECT_PENDING;
    }
    /* Unverified experiment: the panel follows the live control words
     * immediately, even when it is still repeating an older video frame. */
    if (lc->strict && (!fw_valid || route != 1 || !m->fw_valid ||
        m->fw_route_mode != route || m->fw_select_slot != select ||
        nikon_lut_grid_slot(m->grid_addr) != select)) {
        flags |= LUT_LC_REJECT_SETTING;
    }
    return flags;
}

/* Keep rejected candidates separate from anomalies in actually applied
 * grids. A long reconfiguration can repeat the last frame for many scans.
 * Establish the new route with an observed matching DSP output, never a
 * fixed number of RAW frames since a control word changed. */
static inline uint32_t nikon_lut_lc_on_scanout(NikonLutLifecycleState *lc,
                                               uint64_t scan_frame,
                                               uint64_t raw_gen,
                                               uint64_t current_lv1_gen,
                                               bool nv16,
                                               int candidate,
                                               bool heuristic_recent_grid,
                                               bool fw_valid,
                                               uint32_t fw_route,
                                               uint32_t fw_select,
                                               uint32_t rejected,
                                               bool *out_is_confirmed_miss)
{
    const NikonLutSlotMeta *m = (unsigned)candidate < NIKON_LUT_SLOT_COUNT ?
        &lc->slots[candidate] : NULL;
    uint32_t bank = m ? nikon_lut_grid_slot(m->grid_addr) : UINT32_MAX;
    uint32_t flags = rejected;
    nikon_lut_lc_blank(lc, scan_frame);
    lc->total_video_scans++;
    lc->last_scanned_raw_gen = raw_gen;
    lc->last_scanned_lv1_gen = current_lv1_gen;
    lc->fw_state_valid = fw_valid;
    if (fw_valid) {
        bool changed_route = lc->last_fw_route != fw_route;
        bool changed_select = lc->last_fw_select != fw_select;
        if (lc->fw_state_seen) {
            lc->route_transitions += changed_route;
            lc->select_transitions += changed_select;
        }
        if (!lc->fw_state_seen || changed_route || changed_select) {
            lc->route_established = false;
        }
        lc->last_fw_route = fw_route;
        lc->last_fw_select = fw_select;
        lc->fw_state_seen = true;
    } else {
        lc->route_established = false;
    }

    lc->lut_pending_rejected_scans += !!(rejected & LUT_LC_REJECT_PENDING);
    lc->lut_generation_rejected_scans += !!(rejected & LUT_LC_REJECT_GENERATION);
    lc->lut_setting_rejected_scans += !!(rejected & LUT_LC_REJECT_SETTING);
    if (!nv16 && (!current_lv1_gen || (m && !m->lv1_write_gen))) {
        lc->lut_untracked_scans++;
    }
    if (m && !rejected) {
        bool chosen = fw_valid && fw_route == 1 && fw_select < NIKON_LUT_BANK_COUNT &&
            lc->banks[fw_select].valid && lc->banks[fw_select].hash == m->grid_hash;
        lc->lut_drawn_scans++;
        if (m->picture == LUT_PIC_NEUTRAL && !chosen) {
            lc->lut_neutral_scans++;
        } else if (m->lv1_write_gen == current_lv1_gen) {
            lc->lut_applied_scans++;
        }
        lc->last_applied_slot = candidate;
        lc->last_applied_select = bank;
        lc->last_applied_gen = m->lv1_write_gen;
        lc->last_applied_dsp_req = m->dsp_req_seq;
        lc->last_applied_grid_hash = m->grid_hash;
        lc->last_applied_grid_addr = m->grid_addr;
        if (!m->dsp_completed) {
            lc->lut_before_dsp_complete_scans++;
            flags |= LUT_LC_ANOM_BEFORE_DSP_COMPLETE;
        }
        if (m->lv1_write_gen != current_lv1_gen) {
            lc->lut_wrong_generation_scans++;
            flags |= LUT_LC_ANOM_WRONG_GENERATION;
        }
        if (fw_valid && fw_route == 1 && bank != UINT32_MAX && bank != fw_select &&
            (lc->route_established || (m->fw_valid && m->fw_route_mode == fw_route &&
                                        m->fw_select_slot == fw_select))) {
            lc->lut_stale_setting_scans++;
            flags |= LUT_LC_ANOM_STALE_SETTING;
        } else if (fw_valid && (fw_route != 1 || (bank != UINT32_MAX && bank != fw_select))) {
            lc->lut_transition_held_scans++;
            flags |= LUT_LC_TRANSITION_HELD;
        } else if (fw_valid && fw_route == 1 && bank == fw_select && m->fw_valid &&
                   m->fw_route_mode == fw_route && m->fw_select_slot == fw_select &&
                   current_lv1_gen && !flags) {
            lc->route_established = true;
        }
        /* The old counters above accept this scan. The picture is Log. The
         * selected bank itself may hold an identity table on purpose. */
        if (fw_valid && fw_route == 1 && m->picture == LUT_PIC_NEUTRAL &&
            fw_select < NIKON_LUT_BANK_COUNT && lc->banks[fw_select].read &&
            lc->banks[fw_select].hash != m->grid_hash &&
            (!lc->banks[fw_select].valid ||
             lc->banks[fw_select].deviation > NIKON_LUT_NEAR_MAX_DEV)) {
            lc->lut_neutral_table_scans++;
            flags |= LUT_LC_ANOM_NEUTRAL_TABLE;
        }
    } else if (nv16) {
        lc->lut_nv16_unmatched_scans++;
    } else if (!fw_valid) {
        if (heuristic_recent_grid) {
            lc->lut_suspected_misses++;
            flags |= LUT_LC_ANOM_SUSPECTED_MISS;
        } else {
            lc->lut_unknown_scans++;
        }
    } else if (fw_route != 1u) {
        lc->lut_legitimate_off_scans++;
    } else if (lc->route_established ||
               (m && bank == fw_select && m->lv1_write_gen == current_lv1_gen &&
                current_lv1_gen && rejected == LUT_LC_REJECT_PENDING)) {
        lc->lut_confirmed_misses++;
        flags |= LUT_LC_ANOM_CONFIRMED_MISS;
    } else {
        lc->lut_transition_misses++;
        flags |= LUT_LC_ANOM_TRANSITION_MISS;
    }
    if (out_is_confirmed_miss) {
        *out_is_confirmed_miss = (flags & LUT_LC_ANOM_CONFIRMED_MISS) != 0;
    }
    nikon_lut_lc_record(lc, scan_frame, raw_gen, current_lv1_gen,
                        m ? m->lv1_write_gen : 0, m ? m->dsp_req_seq : 0,
                        flags, fw_route, fw_select, lc->last_applied_select,
                        candidate);
    return flags;
}

static inline void nikon_lut_lc_wrong_close(NikonLutLifecycleState *lc)
{
    memset(&lc->wrong, 0, sizeof(lc->wrong));
    lc->wrong_run = lc->wrong_ns = 0;
}

/* A scan without video. It neither ends a run of wrong pictures nor counts
 * as one, and its duration is not charged to either. */
static inline void nikon_lut_lc_present_blank(NikonLutLifecycleState *lc, uint64_t now)
{
    nikon_lut_lc_check_source(lc, now);
    lc->present_ns = now;
    lc->buffer.seen = false;
    lc->repeat_run = lc->repeat_ns = 0;
    lc->last_verdict = (NikonLutVerdict) {0};
}

/* Judge the picture that the compositor is about to draw. Call it once for
 * each scan with video, after nikon_lut_lc_on_scanout(). */
static inline NikonLutVerdict nikon_lut_lc_present(NikonLutLifecycleState *lc,
                                                   const NikonLutScan *p)
{
    NikonLutVerdict r = {0};
    const NikonLutSlotMeta *m = !p->nv16 && (unsigned)p->slot < NIKON_LUT_SLOT_COUNT ?
        &lc->slots[p->slot] : NULL;
    uint64_t step = lc->present_ns && p->virtual_ns > lc->present_ns ?
        p->virtual_ns - lc->present_ns : 0;
    lc->present_ns = p->virtual_ns;
    nikon_lut_lc_check_source(lc, p->virtual_ns);
    r.incidents |= (lc->source.pending ? LUT_INC_PRODUCER_STALL : 0) |
                   (lc->source.loop_pending ? LUT_INC_STALL_LOOP : 0);
    lc->source.pending = lc->source.loop_pending = false;

    /* 1. The picture. */
    bool older = (p->rejected & LUT_LC_REJECT_GENERATION) != 0;
    if (m && !p->in_ram && m->lv1_write_gen != p->lv1_gen) {
        /* The table belongs to the picture before the last write. Whatever
         * the compositor draws, the buffer holds what the scaler wrote. */
        older = true;
        m = NULL;
    }
    bool passed = p->in_ram ? p->ram_hash != 0 : m != NULL;
    if (passed && p->in_ram) {
        r.grid_hash = p->ram_hash;
        r.picture = nikon_lut_lc_name_table(lc, p->ram_hash,
                                            nikon_lut_lc_known_deviation(lc, p->ram_hash),
                                            p->fw_valid ? p->fw_select : UINT32_MAX);
    } else if (passed) {
        r.grid_hash = m->grid_hash;
        r.picture = m->picture;
        /* A bank may have become readable since the request. */
        if (r.picture == LUT_PIC_OTHER || r.picture == LUT_PIC_UNKNOWN) {
            r.picture = nikon_lut_lc_name_table(lc, m->grid_hash, m->grid_deviation,
                                                p->fw_valid ? p->fw_select : UINT32_MAX);
        }
    } else {
        /* Without a record of the last write its contents are not known. A
         * rejected table is different: the compositor had one and drew none. */
        bool unknown = p->in_ram ? p->ram_unknown : !p->nv16 && !p->lv1_gen && !p->rejected;
        r.picture = unknown ? LUT_PIC_UNKNOWN : LUT_PIC_LOG;
    }
    bool twice = false;
    if (passed && p->in_ram && p->ram_before) {
        /* A neutral table changes nothing, whichever pass it was. */
        uint8_t before = nikon_lut_lc_name_table(lc, p->ram_before,
            nikon_lut_lc_known_deviation(lc, p->ram_before), UINT32_MAX);
        if (r.picture == LUT_PIC_NEUTRAL && before != LUT_PIC_NEUTRAL) {
            r.grid_hash = p->ram_before;
            r.picture = before;
        } else {
            twice = before != LUT_PIC_NEUTRAL;
        }
    }
    if (passed && p->rows && !p->rows_done) {   /* the pass has not reached any row */
        passed = false;
        r.grid_hash = 0;
        r.picture = LUT_PIC_LOG;
    }
    bool plain = r.picture == LUT_PIC_LOG || r.picture == LUT_PIC_NEUTRAL;
    bool partial = passed && !plain && p->rows_done < p->rows;
    twice = twice && passed;
    bool table = r.picture >= LUT_PIC_LUT && !partial && !twice;
    if (partial || twice) {
        r.picture = LUT_PIC_OTHER;
        lc->partial_scans += partial;
        lc->double_pass_scans += twice;
    }
    r.rows = p->rows;
    r.rows_done = p->rows_done;
    r.y = p->y;
    r.gen = p->lv1_gen;
    lc->picture_scans[r.picture]++;

    /* 2. The buffer: same one again, an older one, or a new one. */
    bool same = lc->buffer.seen && lc->buffer.y == p->y && lc->buffer.uv == p->uv &&
        (p->lv1_gen || lc->buffer.gen ? lc->buffer.gen == p->lv1_gen
                                      : lc->buffer.raw == p->raw_gen);
    if (same) {
        lc->repeat_scans++;
        lc->repeat_run++;
        lc->repeat_ns = p->virtual_ns - lc->buffer.since_ns;
        lc->repeat_run_max = lc->repeat_run > lc->repeat_run_max ? lc->repeat_run : lc->repeat_run_max;
        lc->repeat_ns_max = lc->repeat_ns > lc->repeat_ns_max ? lc->repeat_ns : lc->repeat_ns_max;
        if (lc->repeat_ns >= NIKON_LUT_STALL_NS && !lc->buffer.stalled) {
            /* Only the time in which the source ran counts for the LCD. */
            uint64_t from = lc->buffer.since_ns > lc->source.running_ns ?
                lc->buffer.since_ns : lc->source.running_ns;
            if (!lc->source.seen) {         /* no scaler events: all that is known */
                lc->buffer.stalled = true;
                lc->producer_stalls++;
                r.incidents |= LUT_INC_PRODUCER_STALL;
            } else if (!lc->source.counted && p->virtual_ns >= from + NIKON_LUT_STALL_NS &&
                       lc->source.last_write_ns > from + NIKON_LUT_STALL_NS / 2) {
                lc->buffer.stalled = true;
                lc->lcd_frozen++;
                r.incidents |= LUT_INC_LCD_FROZEN;
            }
        }
    } else {
        /* A few blank scans in between change nothing, a restart does. */
        if (p->lv1_gen && p->lv1_gen < lc->buffer.gen &&
            (lc->buffer.seen || p->virtual_ns <= lc->buffer.last_ns + NIKON_LUT_STALE_GAP_NS)) {
            lc->older_buffer_scans++;
            r.incidents |= LUT_INC_REPEAT_STALE;
        }
        lc->buffer.y = p->y;
        lc->buffer.uv = p->uv;
        lc->buffer.gen = p->lv1_gen;
        lc->buffer.raw = p->raw_gen;
        lc->buffer.since_ns = p->virtual_ns;
        lc->buffer.seen = true;
        lc->buffer.stalled = false;
        lc->repeat_run = lc->repeat_ns = 0;
    }
    lc->buffer.last_ns = p->virtual_ns;

    /* Written again while the LCD holds it: nothing in the firmware prevents
     * this once the handover stops for a whole turn of the buffer ring. */
    if (!lc->handover.seen || lc->handover.y != p->y || lc->handover.uv != p->uv) {
        nikon_lut_lc_on_handover(lc, p->y, p->uv, p->lv1_gen, p->virtual_ns);
        lc->handover.known = false;
    }
    bool overwritten = lc->handover.gen && lc->handover.gen != p->lv1_gen;
    lc->overwritten_scans += overwritten;
    r.handover_known = lc->handover.known;
    r.handover_age_ns = p->virtual_ns > lc->handover.ns ? p->virtual_ns - lc->handover.ns : 0;
    if (r.handover_age_ns > lc->handover_age_ns_max) {
        lc->handover_age_ns_max = r.handover_age_ns;
    }

    /* 3. What the settings ask for. With the route off neither the selected
     * bank nor its contents matter. An unreadable state is not a change. */
    const NikonLutBank *bank = p->fw_valid && p->fw_select < NIKON_LUT_BANK_COUNT ?
        &lc->banks[p->fw_select] : NULL;
    bool known = p->fw_valid && !p->nv16 &&
        (p->fw_route == 0 || (p->fw_route == 1 && bank && bank->read));
    if (known) {
        uint32_t select = p->fw_route ? p->fw_select : 0;
        uint64_t hash = p->fw_route ? bank->hash : 0;
        bool changed = lc->want.seen && (lc->want.route != p->fw_route ||
            lc->want.select != select || lc->want.hash != hash);
        r.wanted_hash = hash;
        if (changed) {
            /* The picture is now judged by a new wish. Log stays wrong when
             * only the bank changed, so a bank that keeps changing cannot
             * cut a lasting loss into short runs. */
            if (lc->want.route != p->fw_route || !plain) {
                nikon_lut_lc_wrong_close(lc);
            }
            lc->wrong.from_right = false;
            lc->want.change_from_table = lc->want.route == 1 && lc->want.settled &&
                p->fw_route == 1;
            /* Another table of a route that is on is no reason to stop the pass. */
            lc->want.route_used &= lc->want.route == p->fw_route;
            lc->wanted_changes++;
            r.incidents |= LUT_INC_INTENTIONAL;
        }
        if (changed || !lc->want.seen) {
            lc->want.change_gen = changed ? lc->want.newest_gen : 0;
            lc->want.changed_ns = p->virtual_ns;
            lc->want.settled = lc->want.had_table = lc->want.log_in_change = false;
            lc->table.gap_changed = true;
        }
        lc->want.seen = true;
        lc->want.route = p->fw_route;
        lc->want.select = select;
        lc->want.hash = hash;
        lc->want.valid = !p->fw_route || bank->valid;
    }
    if (p->lv1_gen > lc->want.newest_gen) {
        lc->want.newest_gen = p->lv1_gen;
    }

    /* 4. Compare. */
    r.verdict = LUT_VERDICT_UNKNOWN;
    if (p->nv16) {
        r.why = LUT_WHY_NV16;
    } else if (!p->fw_valid || p->fw_route > 1) {
        r.why = LUT_WHY_FW_UNKNOWN;
    } else if (!known) {
        r.why = LUT_WHY_BANK_UNREAD;
    } else if (r.picture == LUT_PIC_UNKNOWN && !(p->fw_route && bank->valid &&
                                                 bank->hash == r.grid_hash)) {
        r.why = !passed ? LUT_WHY_NO_RECORD : older ? 0 : LUT_WHY_NEAR_IDENTITY;
    } else if (p->fw_route == 0) {
        r.verdict = plain ? LUT_VERDICT_OK : LUT_VERDICT_WRONG;
        r.why = plain ? 0 : LUT_WHY_NOT_OFF;
    } else if (bank->valid && r.grid_hash == bank->hash) {
        /* also a chosen identity table */
        r.verdict = !partial && !twice ? LUT_VERDICT_OK : bank->deviation <= NIKON_LUT_NEAR_MAX_DEV ?
            LUT_VERDICT_UNKNOWN : LUT_VERDICT_WRONG;
    } else if (!bank->valid && !plain) {
        r.why = LUT_WHY_BANK_INVALID;
    } else if (plain && bank->valid && bank->deviation <= NIKON_LUT_NEAR_MAX_DEV) {
        r.why = LUT_WHY_NEAR_IDENTITY;
    } else {
        r.verdict = LUT_VERDICT_WRONG;
        r.why = passed ? (plain ? LUT_WHY_NEUTRAL : LUT_WHY_OTHER_TABLE) :
            p->rejected ? LUT_WHY_REJECTED : older ? 0 : LUT_WHY_NO_PASS;
        if (!bank->valid) {
            r.why |= LUT_WHY_BANK_INVALID;
        }
    }
    r.why |= (partial ? LUT_WHY_PARTIAL : 0) | (twice ? LUT_WHY_DOUBLE_PASS : 0) | (overwritten ? LUT_WHY_OVERWRITTEN : 0) |
             (older ? LUT_WHY_OLDER_JOB : 0);
    if (lc->lag.warned) {
        lc->lag.warned = false;
        r.incidents |= LUT_INC_LAG;
    }
    const NikonLutPass *pass = p->nv16 ? NULL : nikon_lut_lc_pass(lc, p->lv1_gen);
    if (pass && pass->failed && plain) {
        lc->job_failed_scans++;
        r.why |= LUT_WHY_JOB_FAILED;
    } else if (pass && !m && !older && !p->rejected && !p->in_ram) {
        lc->lut_evicted_scans++;
        r.why |= LUT_WHY_EVICTED;
    } else if (!pass && plain && p->lv1_gen && !p->nv16 && p->fw_valid && p->fw_route == 1) {
        lc->job_missing_scans++;
        r.why |= LUT_WHY_JOB_MISSING;
    }
    if (r.verdict == LUT_VERDICT_WRONG) {
        if (!lc->want.had_table && lc->want.route) {
            r.why |= LUT_WHY_NEVER_APPLIED;
        }
        if (p->plan_known && !p->plan_lut && p->fw_route) {
            r.why |= LUT_WHY_PLAN_OFF;
            lc->plan_off_scans++;
            /* The setting is on, but this mode has never used it (for
             * example an SDR codec). Not an error of the picture path. */
            if (!lc->want.route_used) {
                r.verdict = LUT_VERDICT_UNKNOWN;
            }
        }
    }
    if (r.verdict == LUT_VERDICT_WRONG && !lc->want.settled && lc->want.change_gen &&
        p->lv1_gen && p->lv1_gen <= lc->want.change_gen) {
        r.verdict = LUT_VERDICT_HELD;
    }
    lc->verdict_scans[r.verdict]++;

    /* 5. Runs. An undecided scan neither proves nor ends an error. */
    if (r.verdict == LUT_VERDICT_WRONG) {
        if (!lc->wrong.open) {
            lc->wrong.open = true;
            lc->wrong.from_right = lc->want.settled;
            lc->wrong.since_ns = p->virtual_ns;
            lc->wrong_runs++;
            if (lc->want.settled) {
                r.incidents |= LUT_INC_LOSS;
            }
        } else {
            lc->wrong_ns += step;
            lc->wrong_ns_total += step;
        }
        if (!lc->first_wrong_scan) {
            lc->first_wrong_scan = p->scan;
            lc->first_wrong_ns = p->virtual_ns;
        }
        lc->last_wrong_scan = p->scan;
        *(lc->want.settled ? &lc->wrong_settled_scans : &lc->wrong_transition_scans) += 1;
        lc->want.log_in_change |= plain && !lc->want.settled;
        if (!same || !lc->wrong_run) {
            lc->wrong.fresh++;
        }
        lc->wrong_run++;
        lc->wrong_run_max = lc->wrong_run > lc->wrong_run_max ? lc->wrong_run : lc->wrong_run_max;
        lc->wrong_ns_max = lc->wrong_ns > lc->wrong_ns_max ? lc->wrong_ns : lc->wrong_ns_max;
        if (lc->wrong.persistent) {
            lc->persistent_ns_total += step;
        } else if (lc->wrong_ns >= NIKON_LUT_PERSISTENT_HELD_NS ||
                   (lc->wrong_ns >= NIKON_LUT_PERSISTENT_NS &&
                    lc->wrong.fresh >= NIKON_LUT_PERSISTENT_NEW)) {
            lc->wrong.persistent = true;
            lc->persistent_wrongs++;
            lc->persistent_ns_total += lc->wrong_ns;
            r.incidents |= LUT_INC_PERSISTENT_WRONG;
        }
    } else if (r.verdict == LUT_VERDICT_OK) {
        if (lc->wrong.open) {
            /* Shown until now, not only until the last wrong scan. */
            lc->wrong_ns += step;
            lc->wrong_ns_total += step;
            lc->wrong_ns_max = lc->wrong_ns > lc->wrong_ns_max ? lc->wrong_ns : lc->wrong_ns_max;
            if (lc->wrong.persistent) {
                lc->persistent_ns_total += step;
            }
            if (lc->wrong.from_right) {
                lc->flickers++;
                r.incidents |= LUT_INC_FLICKER;
            }
        }
        nikon_lut_lc_wrong_close(lc);
        if (!lc->want.settled) {
            if (lc->want.change_gen || lc->wanted_changes) {
                lc->last_switch_ns = p->virtual_ns - lc->want.changed_ns;
                if (lc->last_switch_ns > lc->worst_switch_ns) {
                    lc->worst_switch_ns = lc->last_switch_ns;
                }
            }
            if (lc->want.change_from_table && lc->want.log_in_change && table) {
                lc->switch_flashes++;
                r.incidents |= LUT_INC_SWITCH_FLASH;
            }
            lc->want.change_from_table = false;
        }
        lc->want.settled = true;
        lc->want.had_table |= p->fw_route == 1;
        lc->want.route_used |= p->fw_route == 1;
    }

    /* 6. Table -> Log -> the same table, from the pictures alone. This also
     * covers scans for which the settings could not be read. NV16 is mostly
     * playback, so only a gap too short for a person counts there. */
    if (table) {
        if (lc->table.hash == r.grid_hash && lc->table.gap_log && !lc->table.gap_changed) {
            if (!lc->table.gap_unverified) {
                lc->lut_log_lut++;
            } else if (p->virtual_ns - lc->table.since_ns <= NIKON_LUT_UNVERIFIED_NS) {
                lc->lut_log_lut++;
                lc->lut_log_lut_unverified++;
                if (!(r.incidents & LUT_INC_FLICKER)) {
                    lc->flickers++;
                }
                r.incidents |= LUT_INC_FLICKER;
            }
        }
        lc->table.hash = r.grid_hash;
        lc->table.gap_log = lc->table.gap_unverified = lc->table.gap_changed = false;
    } else if ((plain || partial) && lc->table.hash) {
        if (!lc->table.gap_log) {
            lc->table.since_ns = p->virtual_ns;
        }
        lc->table.gap_log = true;
        lc->table.gap_unverified |= r.verdict == LUT_VERDICT_UNKNOWN;
    }
    if (r.incidents & LUT_INC_FLICKER) {
        bool more = lc->last_flicker_ns &&
            p->virtual_ns - lc->last_flicker_ns <= NIKON_LUT_FLICKER_GAP_NS;
        lc->flicker_run = more ? lc->flicker_run + 1 : 1;
        lc->flicker_series += lc->flicker_run == 2;
        lc->flicker_run_max = lc->flicker_run > lc->flicker_run_max ? lc->flicker_run : lc->flicker_run_max;
        lc->last_flicker_ns = p->virtual_ns;
    }
    lc->last_verdict = r;
    if (r.verdict == LUT_VERDICT_WRONG) {
        lc->last_wrong = r;
    }
    return r;
}

static inline void __attribute__((format(printf, 4, 5)))
nikon_lut_lc_put(char *out, size_t cap, size_t *len, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    size_t room = *len < cap ? cap - *len : 0;
    int n = vsnprintf(room ? out + *len : NULL, room, format, args);
    va_end(args);
    *len += n > 0 ? (size_t)n : 0;
}

static inline void nikon_lut_lc_put_verdict(char *out, size_t cap, size_t *len,
                                            const char *name, const NikonLutVerdict *v)
{
    static const char *const picture[] = { "UNKNOWN", "LOG", "NEUTRAL", "LUT", "EL", "FC", "OTHER" };
    static const char *const verdict[] = { "UNKNOWN", "OK", "WRONG", "HELD" };
    /* 64-bit hashes as text, JavaScript would round them. */
    nikon_lut_lc_put(out, cap, len, "\"%s\":{\"picture\":\"%s\",\"verdict\":\"%s\",\"why\":%u"
        ",\"incidents\":%u,\"hash\":\"%" PRIx64 "\",\"wanted_hash\":\"%" PRIx64 "\",\"y\":%" PRIu64
        ",\"gen\":%" PRIu64 ",\"rows\":%u,\"rows_done\":%u,\"handover_age_ns\":%" PRIu64
        ",\"handover_known\":%s}", name, picture[v->picture], verdict[v->verdict], v->why,
        v->incidents, v->grid_hash, v->wanted_hash, v->y, v->gen, v->rows, v->rows_done,
        v->handover_age_ns, v->handover_known ? "true" : "false");
}

/* The new fields as the inside of a JSON object, without the braces. Returns
 * the length like snprintf. 4 KiB are enough. */
static inline size_t nikon_lut_lc_picture_json(const NikonLutLifecycleState *lc,
                                               char *out, size_t cap)
{
    const struct { const char *name; uint64_t value; } field[] = {
#define F(x) { #x, lc->x },
        F(lut_neutral_table_scans)
        F(wrong_settled_scans)
        F(wrong_transition_scans)
        F(wrong_run)
        F(wrong_run_max)
        F(wrong_ns)
        F(wrong_ns_max)
        F(wrong_ns_total)
        F(wrong_runs)
        F(persistent_wrongs)
        F(persistent_ns_total)
        F(flickers)
        F(lut_log_lut)
        F(lut_log_lut_unverified)
        F(switch_flashes)
        F(wanted_changes)
        F(last_switch_ns)
        F(worst_switch_ns)
        F(repeat_scans)
        F(repeat_run)
        F(repeat_run_max)
        F(repeat_ns)
        F(repeat_ns_max)
        F(older_buffer_scans)
        F(producer_stalls)
        F(lut_evicted_scans)
        F(lut_double_pass_submits)
        F(plan_off_scans)
        F(first_wrong_scan)
        F(first_wrong_ns)
        F(last_wrong_scan)
        F(overwritten_scans)
        F(partial_scans)
        F(double_pass_scans)
        F(job_failed_scans)
        F(job_missing_scans)
        F(handover_age_ns_max)
        F(lut_drawn_scans)
        F(lut_neutral_scans)
        F(lag_frames)
        F(lag_frames_max)
        F(lag_ns)
        F(lag_ns_max)
        F(lag_base_frames)
        F(lag_floor_frames)
        F(lag_growths)
        F(lag_untracked_jobs)
        F(stalls_after_input)
        F(stalls_unprompted)
        F(stall_loops)
        F(stall_loop_run_max)
        F(stall_loop_period_ns)
        F(stall_ns_max)
        F(stall_ns_total)
        F(lcd_frozen)
        F(flicker_run)
        F(flicker_run_max)
        F(flicker_series)
        F(flag22_merges)
        F(flag26_merges)
        F(last_merge_ns)
        { "last_flag_merged", lc->last_flag_merged },
#undef F
        { "picture_unknown_scans", lc->picture_scans[LUT_PIC_UNKNOWN] },
        { "picture_log_scans", lc->picture_scans[LUT_PIC_LOG] },
        { "picture_neutral_scans", lc->picture_scans[LUT_PIC_NEUTRAL] },
        { "picture_lut_scans", lc->picture_scans[LUT_PIC_LUT] },
        { "picture_el_scans", lc->picture_scans[LUT_PIC_EL] },
        { "picture_fc_scans", lc->picture_scans[LUT_PIC_FC] },
        { "picture_other_scans", lc->picture_scans[LUT_PIC_OTHER] },
        { "verdict_unknown_scans", lc->verdict_scans[LUT_VERDICT_UNKNOWN] },
        { "verdict_ok_scans", lc->verdict_scans[LUT_VERDICT_OK] },
        { "verdict_wrong_scans", lc->verdict_scans[LUT_VERDICT_WRONG] },
        { "verdict_held_scans", lc->verdict_scans[LUT_VERDICT_HELD] },
    };
    size_t len = 0;
    for (size_t i = 0; i < sizeof(field) / sizeof(field[0]); i++) {
        nikon_lut_lc_put(out, cap, &len, "\"%s\":%" PRIu64 ",", field[i].name, field[i].value);
    }
    nikon_lut_lc_put_verdict(out, cap, &len, "shown", &lc->last_verdict);
    nikon_lut_lc_put(out, cap, &len, ",");
    nikon_lut_lc_put_verdict(out, cap, &len, "last_wrong", &lc->last_wrong);
    const NikonLutStall *t = &lc->last_stall;
    nikon_lut_lc_put(out, cap, &len, ",\"last_stall\":{\"start_ns\":%" PRIu64 ",\"length_ns\":%" PRIu64
        ",\"since_input_ns\":%" PRId64 ",\"period_ns\":%" PRIu64 ",\"loop_run\":%u,\"open\":%s}",
        t->start_ns, t->length_ns, (int64_t)t->since_input_ns, t->period_ns, t->loop_run,
        t->open ? "true" : "false");
    return len;
}

#endif /* NIKON_LUT_LIFECYCLE_H */
