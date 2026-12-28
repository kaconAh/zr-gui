/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Optional timing model of the preview chain (ZR_TIMING_MODEL, machine property
 * timing-model-config). Off by default: then nothing here is consulted and the
 * traces are those of a build without it.
 *
 * Every number is an EXPERIMENTAL PARAMETER. None was measured on a camera, and
 * a value at which some firmware starts to flicker is a sensitivity of this
 * model, not a property of the hardware. All times are guest virtual time and
 * all random draws come from the seed. The host clock is never read.
 *
 *   lcd_hz, raw_hz        25, 29.97, 59.94, 60, 60000/1001; 0 = previous clock.
 *                         raw_hz drives the free ISP tick, not the source clock
 *                         that the firmware programs.
 *   *_phase_ns, *_ppm     edge k is at phase + k * period from virtual time 0,
 *                         whenever the timer is armed: no phase is fixed by boot
 *   lcd_fetch_ns          registers are latched at VSYNC, RAM is read this much later
 *   dsp_start_ns=a:b      submission -> first read of table and picture
 *   dsp_run_ns=a:b        first read -> last row written back (0:0 = 1 ms)
 *   dsp_early_reply_ns    hypothesis: the reply precedes the last write
 *   dsp_in_place=1        the pass rewrites the picture in guest RAM, top to bottom;
 *                         the LCD then shows what RAM holds, converted or not
 *   dsp_queue=0           refuse a job for the busy channel as before; default 1: it waits
 *   src_follow=1          without src_free (default, also with the model off): in VIDEO
 *                         live view the ISP runs 1 ms after its input. 0 returns to its
 *                         own free 33.3 ms clock, which drifts by its retries and
 *                         catches up with output pairs that no camera makes
 *   src_free=1            the source never waits for the pipeline
 *   src_latency_ns=a:b    source cycle -> ISP output of that input (0:0 = at once)
 *   src_depth             inputs in flight before one is lost
 *   src_hz                sensor rate of the selected mode while the firmware has
 *                         programmed none that the board knows; without it live view
 *                         outside a recording runs at the lab's fixed 30 Hz.
 *                         "mode": from the recording frame rate set in the camera
 *   src_ppm               deviation of the programmed source period
 *   src_ignore_encoder=1  do not hold the source for the encoder either
 *   src_pair_first/_count/_every, src_pair_gap_ns (up to 10 ms)   stress: such an
 *                         input leaves one period late, the next one the gap after it
 *   src_hold_frames=N, src_hold_ns=T, src_hold_first=a:b, src_hold_every   stress: N
 *                         more inputs stay in the pipeline for T, so N more frontend
 *                         headers are out; starts at an input drawn by seed, again
 *                         every so many inputs (0: once)
 *   src_stall_first/_count/_ns   stress: extra latency of inputs first..first+count-1
 */
#ifndef NIKON_TIMING_MODEL_H
#define NIKON_TIMING_MODEL_H

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NIKON_TM_MAX_NS    UINT64_C(1000000000)
#define NIKON_TM_FETCH_MAX UINT64_C(8000000)     /* below half of any LCD period here */
#define NIKON_TM_DEPTH     64u
#define NIKON_TM_SLOTS     16u   /* NIKON_LUT_SLOT_COUNT */
#define NIKON_TM_BUFFERS   64u                   /* C2.00: three outputs, 12 pictures each */
#define NIKON_TM_CPU_NS    UINT64_C(1000000)     /* previous assumption, not measured */

typedef struct NikonTmClock {
    uint32_t num, den;          /* Hz = num / den; num 0 = clock not used */
    int64_t phase_ns, ppm;
} NikonTmClock;

typedef struct NikonTmRange { uint64_t min, max; } NikonTmRange;

/* One picture rewritten in place, belongs to a preview LUT slot. */
typedef struct NikonTmPass { uint64_t request, begin_ns, end_ns; } NikonTmPass;

/* What a picture in RAM holds: rows lo .. hi - 1 passed the LUT since the last
 * write of the scaler, by request. before = table of an earlier pass over rows that
 * the scaler has not written since, UINT64_MAX when those had different tables. */
typedef struct NikonTmBuffer {
    uint64_t y, uv, bytes, request, hash, before, used;     /* bytes of the Y plane */
    unsigned height, lo, hi;
} NikonTmBuffer;

typedef struct NikonTmInput { uint64_t seq, in_ns, due_ns; } NikonTmInput;

typedef struct NikonTimingModel {
    /* parameters */
    bool enabled, in_place, queue, src_follow, src_mode, src_free, src_ignore_encoder;
    uint64_t seed;
    NikonTmClock lcd, raw, src;
    uint64_t lcd_fetch_ns, early_reply_ns;
    NikonTmRange dsp_start, dsp_run, src_latency;
    uint32_t src_depth;
    int64_t src_ppm;
    uint64_t stall_first, stall_count, stall_ns;
    uint64_t hold_frames, hold_ns, hold_every;
    NikonTmRange hold_first;
    uint64_t pair_first, pair_count, pair_every, pair_gap_ns;
    /* run state */
    uint64_t hold_input, hold_until_ns, holds;   /* next start, end of the current one */
    uint64_t rng_dsp, rng_src;  /* separate: LUT jobs do not shift source draws */
    NikonTmPass pass[NIKON_TM_SLOTS];
    NikonTmBuffer buffer[NIKON_TM_BUFFERS];
    uint64_t buffer_use;
    NikonTmInput fifo[NIKON_TM_DEPTH];
    uint32_t head, count, delivered;    /* delivered: of these, taken by the receiver */
    uint64_t src_next_ns;
    /* telemetry */
    uint64_t dsp_jobs, dsp_queued, dsp_queue_full, partial_scans, repeated_passes;
    uint64_t src_inputs, src_outputs, src_rejected, src_flushed, src_unmatched;
    uint64_t src_encoder_holds, src_latency_last, src_latency_max;
    uint32_t src_peak;
} NikonTimingModel;

static inline uint64_t nikon_tm_draw(uint64_t *state, NikonTmRange r)
{
    if (r.max <= r.min) {
        return r.min;
    }
    uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));      /* SplitMix64 */
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return r.min + (z ^ (z >> 31)) % (r.max - r.min + 1);
}

static inline int64_t nikon_tm_edge(const NikonTmClock *c, int64_t k)
{
    /* k * 1e9 * den / num / (1 + ppm / 1e6), exact: no error adds up */
    __int128 t = (__int128)k * 1000000000 * c->den * 1000000;
    __int128 d = (__int128)c->num * (1000000 + c->ppm);
    return c->phase_ns + (int64_t)(t / d);
}

static inline uint64_t nikon_tm_period(const NikonTmClock *c)
{
    return (uint64_t)(nikon_tm_edge(c, 1) - c->phase_ns);
}

/* Smallest edge later than after_ns. */
static inline int64_t nikon_tm_next_edge(const NikonTmClock *c, int64_t after_ns)
{
    int64_t k = (after_ns - c->phase_ns) / (int64_t)nikon_tm_period(c) - 1;
    k = k < 0 ? 0 : k;
    while (nikon_tm_edge(c, k) <= after_ns) {
        k++;
    }
    while (k > 0 && nikon_tm_edge(c, k - 1) > after_ns) {
        k--;
    }
    return nikon_tm_edge(c, k);
}

/* Delay to the edge after the one being served. An injected jitter may fire a
 * little before its edge; that edge must not be served twice. */
static inline uint64_t nikon_tm_delay(const NikonTmClock *c, uint64_t now, bool ticking)
{
    uint64_t after = now + (ticking ? nikon_tm_period(c) / 2 : 0);
    return (uint64_t)nikon_tm_next_edge(c, (int64_t)after) - now;
}

/* ---- DSP pass ---- */

static inline uint64_t nikon_tm_dsp_start(NikonTimingModel *m)
{
    m->dsp_jobs++;
    return nikon_tm_draw(&m->rng_dsp, m->dsp_start);
}

static inline uint64_t nikon_tm_dsp_run(NikonTimingModel *m)
{
    return m->dsp_run.max ? nikon_tm_draw(&m->rng_dsp, m->dsp_run) : NIKON_TM_CPU_NS;
}

static inline uint64_t nikon_tm_reply_delay(const NikonTimingModel *m, uint64_t run_ns)
{
    return run_ns > m->early_reply_ns ? run_ns - m->early_reply_ns : 0;
}

/* Rows of the picture already written back at now. The end is inclusive: a scan
 * at the very instant of the last write reads the whole result. */
static inline unsigned nikon_tm_rows(const NikonTmPass *p, uint64_t now, unsigned height)
{
    if (now >= p->end_ns) {
        return height;
    }
    if (now <= p->begin_ns) {
        return 0;
    }
    return (unsigned)((unsigned __int128)height * (now - p->begin_ns) /
                      (p->end_ns - p->begin_ns));
}

static inline NikonTmBuffer *nikon_tm_buffer(NikonTimingModel *m, uint64_t y, uint64_t uv)
{
    for (unsigned i = 0; i < NIKON_TM_BUFFERS; i++) {
        if (m->buffer[i].used && m->buffer[i].y == y && m->buffer[i].uv == uv) {
            return &m->buffer[i];
        }
    }
    return NULL;
}

/* The scaler wrote a whole new picture. */
static inline void nikon_tm_buffer_written(NikonTimingModel *m, uint64_t y, uint64_t uv,
                                           unsigned height, unsigned pitch)
{
    NikonTmBuffer *b = nikon_tm_buffer(m, y, uv);
    if (!b) {
        b = &m->buffer[0];
        for (unsigned i = 1; i < NIKON_TM_BUFFERS; i++) {
            b = m->buffer[i].used < b->used ? &m->buffer[i] : b;
        }
    }
    *b = (NikonTmBuffer) { .y = y, .uv = uv, .bytes = (uint64_t)height * pitch,
                           .height = height, .used = ++m->buffer_use };
}

/* Any writer, before its first byte: what these buffers hold is no longer known. */
static inline void nikon_tm_buffer_lost(NikonTimingModel *m, uint64_t at, uint64_t bytes)
{
    for (unsigned i = 0; i < NIKON_TM_BUFFERS; i++) {
        NikonTmBuffer *b = &m->buffer[i];
        if (b->used && ((at < b->y + b->bytes && b->y < at + bytes) ||
                        (at < b->uv + b->bytes / 2 && b->uv < at + bytes))) {
            *b = (NikonTmBuffer) { 0 };
        }
    }
}

/* Rows from .. to - 1 were converted by request. One pass goes from top to bottom,
 * so its rows are one span even when the scaler wrote in the middle of it. */
static inline void nikon_tm_buffer_converted(NikonTimingModel *m, uint64_t y, uint64_t uv,
                                             uint64_t request, uint64_t hash,
                                             unsigned from, unsigned to)
{
    NikonTmBuffer *b = nikon_tm_buffer(m, y, uv);
    if (!b || from >= to) {
        return;
    }
    if (b->request != request) {
        if (b->hi > b->lo) {
            b->before = !b->before || b->before == b->hash ? b->hash : UINT64_MAX;
        }
        b->request = request;
        b->hash = hash;
        b->lo = from;
    }
    b->hi = to;
}

/* ---- source and pipeline ---- */

static inline uint64_t nikon_tm_src_period(const NikonTimingModel *m, uint64_t period)
{
    return (uint64_t)((__int128)period * 1000000 / (1000000 + m->src_ppm));
}

/* Next source edge. It continues from the previous edge, not from the time the
 * callback ran, and does not replay edges missed while the guest had no source. */
static inline uint64_t nikon_tm_src_next(NikonTimingModel *m, uint64_t now, uint64_t period)
{
    period = nikon_tm_src_period(m, period);
    uint64_t next = m->src_next_ns + period;
    if (!m->src_next_ns || next <= now || next > now + period) {
        next = now + period;
    }
    return m->src_next_ns = next;
}

static inline bool nikon_tm_src_late(const NikonTimingModel *m, uint64_t input)
{
    uint64_t n = input - m->pair_first;
    return input >= m->pair_first && n < m->pair_count &&
        (m->pair_every < 2 || n % m->pair_every == 0);
}

/* false: the pipeline is full and this input is lost */
static inline bool nikon_tm_src_push(NikonTimingModel *m, uint64_t now, uint64_t period)
{
    m->src_inputs++;
    uint64_t latency = nikon_tm_draw(&m->rng_src, m->src_latency);
    if (m->stall_ns && m->src_inputs >= m->stall_first &&
        m->src_inputs - m->stall_first < m->stall_count) {
        latency += m->stall_ns;
    }
    if (m->count >= m->src_depth) {
        m->src_rejected++;
        return false;
    }
    if (m->hold_frames && m->hold_input && m->src_inputs >= m->hold_input) {
        m->hold_until_ns = now + m->hold_ns;
        m->hold_input = m->hold_every ? m->src_inputs + m->hold_every : 0;
        m->holds++;
    }
    if (m->hold_frames && now < m->hold_until_ns) {
        latency += m->hold_frames * nikon_tm_src_period(m, period);
    }
    /* Two pictures cannot be further apart than their inputs. */
    uint64_t apart = nikon_tm_src_period(m, period);
    uint64_t gap = m->pair_gap_ns < apart ? m->pair_gap_ns : apart;
    if (nikon_tm_src_late(m, m->src_inputs)) {
        latency += apart - gap;
    }
    uint64_t due = now + latency;
    if (m->count) {             /* pictures leave in order */
        uint64_t last = m->fifo[(m->head + m->count - 1) % NIKON_TM_DEPTH].due_ns;
        due = due < last ? last : due;
        if (nikon_tm_src_late(m, m->src_inputs - 1)) {
            due = last + gap;
        }
    }
    m->fifo[(m->head + m->count++) % NIKON_TM_DEPTH] =
        (NikonTmInput) { m->src_inputs, now, due };
    m->src_peak = m->count > m->src_peak ? m->count : m->src_peak;
    return true;
}

static inline const NikonTmInput *nikon_tm_src_head(const NikonTimingModel *m)
{
    return m->count ? &m->fifo[m->head] : NULL;
}

static inline void nikon_tm_src_delivered(NikonTimingModel *m)
{
    m->delivered += m->delivered < m->count;
}

/* One ISP output. Returns the finished input, seq 0 when none was in flight. */
static inline NikonTmInput nikon_tm_src_pop(NikonTimingModel *m, uint64_t now)
{
    m->src_outputs++;
    if (!m->count) {
        m->src_unmatched++;
        return (NikonTmInput) { 0, 0, 0 };
    }
    NikonTmInput done = m->fifo[m->head];
    m->head = (m->head + 1) % NIKON_TM_DEPTH;
    m->count--;
    m->delivered -= m->delivered > 0;
    m->src_latency_last = now - done.in_ns;
    if (m->src_latency_last > m->src_latency_max) {
        m->src_latency_max = m->src_latency_last;
    }
    return done;
}

/* The source was stopped or its route changed: nobody takes these any more. */
static inline void nikon_tm_src_flush(NikonTimingModel *m)
{
    m->src_flushed += m->count;
    m->count = m->delivered = 0;
}

/* ---- configuration ---- */

static inline bool nikon_tm_number(const char *v, int64_t min, int64_t max, int64_t *out)
{
    char *end;
    if (!*v || *v == ' ') {
        return false;
    }
    long long n = strtoll(v, &end, 0);
    if (end == v || *end || n < min || n > max) {
        return false;
    }
    *out = n;
    return true;
}

static inline bool nikon_tm_parse_range(char *v, NikonTmRange *r)
{
    int64_t a, b;
    char *colon = strchr(v, ':');
    if (colon) {
        *colon = 0;
    }
    if (!nikon_tm_number(v, 0, (int64_t)NIKON_TM_MAX_NS, &a)) {
        return false;
    }
    b = a;
    if (colon && !nikon_tm_number(colon + 1, a, (int64_t)NIKON_TM_MAX_NS, &b)) {
        return false;
    }
    *r = (NikonTmRange) { (uint64_t)a, (uint64_t)b };
    return true;
}

static inline bool nikon_tm_parse_hz(char *v, NikonTmClock *c)
{
    static const struct { const char *name; uint32_t num; } ntsc[] = {
        { "23.976", 24000 }, { "29.97", 30000 }, { "59.94", 60000 }, { "119.88", 120000 },
    };
    int64_t num, den = 1;
    for (unsigned i = 0; i < sizeof(ntsc) / sizeof(ntsc[0]); i++) {
        if (!strcmp(v, ntsc[i].name)) {
            c->num = ntsc[i].num;
            c->den = 1001;
            return true;
        }
    }
    char *slash = strchr(v, '/');
    if (slash) {
        *slash = 0;
        if (!nikon_tm_number(slash + 1, 1, 100000, &den)) {
            return false;
        }
    }
    if (!nikon_tm_number(v, 0, 10000000, &num) ||
        (num && (num < 10 * den || num > 120 * den))) {
        return false;
    }
    c->num = (uint32_t)num;
    c->den = (uint32_t)den;
    return true;
}

static inline bool nikon_tm_parse_key(NikonTimingModel *m, const char *k, char *v)
{
    int64_t n;
    if (!strcmp(k, "lcd_hz")) { return nikon_tm_parse_hz(v, &m->lcd); }
    if (!strcmp(k, "raw_hz")) { return nikon_tm_parse_hz(v, &m->raw); }
    if (!strcmp(k, "src_hz") && !strcmp(v, "mode")) { return m->src_mode = true; }
    if (!strcmp(k, "src_hold_first")) { return nikon_tm_parse_range(v, &m->hold_first); }
    if (!strcmp(k, "src_hz")) { return nikon_tm_parse_hz(v, &m->src); }
    if (!strcmp(k, "dsp_start_ns")) { return nikon_tm_parse_range(v, &m->dsp_start); }
    if (!strcmp(k, "dsp_run_ns")) { return nikon_tm_parse_range(v, &m->dsp_run); }
    if (!strcmp(k, "src_latency_ns")) { return nikon_tm_parse_range(v, &m->src_latency); }
#define NUMBER(name, low, high, field) \
    if (!strcmp(k, name)) { \
        if (!nikon_tm_number(v, low, high, &n)) { return false; } \
        m->field = n; \
        return true; \
    }
    NUMBER("seed", 0, INT64_MAX, seed)
    NUMBER("lcd_phase_ns", 0, (int64_t)NIKON_TM_MAX_NS, lcd.phase_ns)
    NUMBER("raw_phase_ns", 0, (int64_t)NIKON_TM_MAX_NS, raw.phase_ns)
    NUMBER("lcd_ppm", -100000, 100000, lcd.ppm)
    NUMBER("raw_ppm", -100000, 100000, raw.ppm)
    NUMBER("lcd_fetch_ns", 0, (int64_t)NIKON_TM_FETCH_MAX, lcd_fetch_ns)
    NUMBER("dsp_early_reply_ns", 0, (int64_t)NIKON_TM_MAX_NS, early_reply_ns)
    NUMBER("dsp_in_place", 0, 1, in_place)
    NUMBER("dsp_queue", 0, 1, queue)
    NUMBER("src_follow", 0, 1, src_follow)
    NUMBER("src_free", 0, 1, src_free)
    NUMBER("src_depth", 1, NIKON_TM_DEPTH, src_depth)
    NUMBER("src_ppm", -100000, 100000, src_ppm)
    NUMBER("src_ignore_encoder", 0, 1, src_ignore_encoder)
    NUMBER("src_hold_frames", 0, 40, hold_frames)
    NUMBER("src_hold_ns", 0, 60000000000, hold_ns)
    NUMBER("src_hold_every", 0, INT64_MAX, hold_every)
    NUMBER("src_pair_first", 1, INT64_MAX, pair_first)
    NUMBER("src_pair_count", 0, INT64_MAX, pair_count)
    NUMBER("src_pair_every", 2, INT64_MAX, pair_every)
    NUMBER("src_pair_gap_ns", 0, 10000000, pair_gap_ns)
    NUMBER("src_stall_first", 1, INT64_MAX, stall_first)
    NUMBER("src_stall_count", 0, INT64_MAX, stall_count)
    NUMBER("src_stall_ns", 0, (int64_t)NIKON_TM_MAX_NS, stall_ns)
#undef NUMBER
    return false;
}

/* "off" or key=value separated by ',' or ';'. On an error *m is unchanged. A new
 * configuration keeps passes and inputs that are already in flight. */
static inline bool nikon_tm_parse(NikonTimingModel *m, const char *text)
{
    NikonTimingModel next = *m;
    next.enabled = next.in_place = next.src_free = next.src_ignore_encoder = false;
    next.queue = true;
    next.src_mode = false;
    next.src_follow = true;
    next.hold_frames = next.hold_ns = next.hold_every = next.hold_until_ns = 0;
    next.hold_first = (NikonTmRange) { 1, 1 };
    next.seed = 1;
    next.lcd = next.raw = next.src = (NikonTmClock) { 0, 1, 0, 0 };
    next.lcd_fetch_ns = next.early_reply_ns = 0;
    next.dsp_start = next.dsp_run = next.src_latency = (NikonTmRange) { 0, 0 };
    next.src_depth = 16;
    next.src_ppm = 0;
    next.stall_first = 1;
    next.stall_count = next.stall_ns = 0;
    next.pair_first = 1;
    next.pair_every = 2;
    next.pair_count = next.pair_gap_ns = 0;
    if (text && *text && strcmp(text, "off") && strcmp(text, "0")) {
        char copy[1024];
        if (strlen(text) >= sizeof(copy)) {
            return false;
        }
        strcpy(copy, text);
        for (char *item = copy; item; ) {
            char *end = strpbrk(item, ",;");
            if (end) {
                *end++ = 0;
            }
            char *eq = strchr(item, '=');
            if (!eq) {
                return false;
            }
            *eq = 0;
            if (!nikon_tm_parse_key(&next, item, eq + 1)) {
                return false;
            }
            item = end;
        }
        next.enabled = true;
    }
    next.rng_dsp = next.seed;
    next.rng_src = next.seed ^ UINT64_C(0x5bd1e9955bd1e995);
    uint64_t rng_hold = next.seed ^ UINT64_C(0xc2b2ae3d27d4eb4f);
    uint64_t hold_first = nikon_tm_draw(&rng_hold, next.hold_first);
    next.hold_input = hold_first ? hold_first : 1;
    *m = next;
    return true;
}

static inline void nikon_tm_format(const NikonTimingModel *m, char *out, size_t size)
{
    if (!m->enabled) {
        snprintf(out, size, "off");
        return;
    }
    snprintf(out, size, "seed=%" PRIu64 ",lcd_hz=%u/%u,lcd_phase_ns=%" PRId64 ",lcd_ppm=%" PRId64
             ",raw_hz=%u/%u,raw_phase_ns=%" PRId64 ",raw_ppm=%" PRId64 ",lcd_fetch_ns=%" PRIu64
             ",dsp_start_ns=%" PRIu64 ":%" PRIu64 ",dsp_run_ns=%" PRIu64 ":%" PRIu64
             ",dsp_early_reply_ns=%" PRIu64 ",dsp_in_place=%d,dsp_queue=%d,src_free=%d"
             ",src_latency_ns=%" PRIu64 ":%" PRIu64 ",src_depth=%u,src_ppm=%" PRId64
             ",src_hz=%u/%u,src_ignore_encoder=%d,src_stall_first=%" PRIu64 ",src_stall_count=%" PRIu64
             ",src_stall_ns=%" PRIu64 ",src_follow=%d,src_pair_first=%" PRIu64 ",src_pair_count=%" PRIu64
             ",src_pair_every=%" PRIu64 ",src_pair_gap_ns=%" PRIu64 "%s"
             ",src_hold_frames=%" PRIu64 ",src_hold_ns=%" PRIu64 ",src_hold_first=%" PRIu64
             ":%" PRIu64 ",src_hold_every=%" PRIu64,
             m->seed, m->lcd.num, m->lcd.den, m->lcd.phase_ns, m->lcd.ppm,
             m->raw.num, m->raw.den, m->raw.phase_ns, m->raw.ppm, m->lcd_fetch_ns,
             m->dsp_start.min, m->dsp_start.max, m->dsp_run.min, m->dsp_run.max,
             m->early_reply_ns, m->in_place, m->queue, m->src_free,
             m->src_latency.min, m->src_latency.max, m->src_depth, m->src_ppm,
             m->src.num, m->src.den, m->src_ignore_encoder, m->stall_first, m->stall_count, m->stall_ns,
             m->src_follow, m->pair_first, m->pair_count, m->pair_every, m->pair_gap_ns,
             m->src_mode ? ",src_hz=mode" : "", m->hold_frames, m->hold_ns,
             m->hold_first.min, m->hold_first.max, m->hold_every);
}

#endif
