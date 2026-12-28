/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Preview pipeline flight recorder. Fixed memory, no allocation, no I/O.
 *
 * Every event goes into one ring. An incident keeps the events before it and
 * then the following ones in a store of its own, so later traffic cannot
 * overwrite the evidence. The first incidents are kept: they are nearest to
 * the cause. What could not be kept is counted, never dropped silently.
 *
 * Event fields equal the columns of ZR_FRAME_TRACE. The structure holds no
 * pointers, so it may live in the board state that a snapshot copies. Not
 * thread safe, QEMU calls it under the global lock. No QEMU or GLib needed. */
#ifndef NIKON_LUT_RING_H
#define NIKON_LUT_RING_H

#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef NIKON_LUT_RING_EVENTS
#define NIKON_LUT_RING_EVENTS   2048u   /* some seconds of live view */
#endif
#ifndef NIKON_LUT_RING_BEFORE
#define NIKON_LUT_RING_BEFORE   256u
#endif
#ifndef NIKON_LUT_RING_AFTER
#define NIKON_LUT_RING_AFTER    256u
#endif
#ifndef NIKON_LUT_RING_INCIDENTS
#define NIKON_LUT_RING_INCIDENTS 4u
#endif
#define NIKON_LUT_RING_AFTER_NS UINT64_C(1000000000)
_Static_assert(NIKON_LUT_RING_BEFORE <= NIKON_LUT_RING_EVENTS, "window exceeds the ring");

typedef struct NikonLutRingEvent {
    uint64_t seq;                       /* from 1, never reused */
    uint64_t virtual_ns, raw, lcd;
    uint64_t y, uv;
    uint32_t w, h, pitch, sub;
    int32_t slot;
    uint32_t aux;                       /* free for the caller, e.g. reasons */
    uint64_t source, epoch;
    char name[24];
} NikonLutRingEvent;

typedef struct NikonLutRingIncident {
    uint64_t trigger_seq, trigger_ns;
    uint32_t kind, why;                 /* kinds seen while it was open */
    uint32_t count, before;
    uint32_t merged;                    /* further triggers in this window */
    uint32_t flag_bits;                 /* event flag bits that were merged, 1 << 22, 1 << 26 */
    uint64_t lag_frames;                /* most pictures the LUT step was behind */
    bool open;
    bool cut;                           /* ended by its size, not by time */
    NikonLutRingEvent events[NIKON_LUT_RING_BEFORE + NIKON_LUT_RING_AFTER];
} NikonLutRingIncident;

typedef struct NikonLutRing {
    bool off;
    uint64_t seq;                       /* events seen since the start */
    uint64_t overwritten;               /* left the ring, normal operation */
    uint64_t incidents_seen, incidents_lost;
    uint64_t uncaptured;                /* events after a lost incident window opened */
    uint64_t lost_until_ns;
    uint32_t incident_count;
    NikonLutRingEvent ring[NIKON_LUT_RING_EVENTS];
    NikonLutRingIncident incident[NIKON_LUT_RING_INCIDENTS];
} NikonLutRing;

static inline void nikon_lut_ring_reset(NikonLutRing *r)
{
    bool off = r->off;
    memset(r, 0, sizeof(*r));
    r->off = off;
}

/* Frees the stores for new incidents. The running ring stays. */
static inline void nikon_lut_ring_rearm(NikonLutRing *r)
{
    memset(r->incident, 0, sizeof(r->incident));
    r->incident_count = 0;
    r->lost_until_ns = 0;
}

static inline NikonLutRingIncident *nikon_lut_ring_open(NikonLutRing *r)
{
    NikonLutRingIncident *i = r->incident_count ? &r->incident[r->incident_count - 1] : NULL;
    return i && i->open ? i : NULL;
}

/* seq and name are filled in here. */
static inline void nikon_lut_ring_add(NikonLutRing *r, const char *name,
                                      const NikonLutRingEvent *event)
{
    if (r->off) {
        return;
    }
    NikonLutRingEvent e = *event;
    memset(e.name, 0, sizeof(e.name));
    memcpy(e.name, name, strnlen(name, sizeof(e.name) - 1));
    r->overwritten += r->seq >= NIKON_LUT_RING_EVENTS;
    e.seq = ++r->seq;
    r->ring[(e.seq - 1) % NIKON_LUT_RING_EVENTS] = e;
    NikonLutRingIncident *i = nikon_lut_ring_open(r);
    if (i) {
        if (e.virtual_ns > i->trigger_ns &&
            e.virtual_ns - i->trigger_ns > NIKON_LUT_RING_AFTER_NS) {
            i->open = false;
        } else {
            i->events[i->count++] = e;
            if (i->count == i->before + NIKON_LUT_RING_AFTER) {
                i->open = false;
                i->cut = true;
            }
        }
    }
    if (!i && e.virtual_ns < r->lost_until_ns) {
        r->uncaptured++;
    }
}

/* Keep the window around the newest event. Record the event that shows the
 * problem first, then call this. */
static inline void nikon_lut_ring_trigger(NikonLutRing *r, uint32_t kind, uint32_t why,
                                          uint32_t flag_bits, uint64_t lag_frames,
                                          uint64_t virtual_ns)
{
    if (r->off || !kind) {
        return;
    }
    r->incidents_seen++;
    NikonLutRingIncident *i = nikon_lut_ring_open(r);
    if (i && (virtual_ns < i->trigger_ns ||
              virtual_ns - i->trigger_ns <= NIKON_LUT_RING_AFTER_NS)) {
        i->kind |= kind;
        i->why |= why;
        i->flag_bits |= flag_bits;
        i->lag_frames = lag_frames > i->lag_frames ? lag_frames : i->lag_frames;
        i->merged++;
        return;
    }
    if (i) {
        i->open = false;
    }
    if (r->incident_count == NIKON_LUT_RING_INCIDENTS) {
        r->incidents_lost++;
        r->lost_until_ns = virtual_ns + NIKON_LUT_RING_AFTER_NS;
        return;
    }
    i = &r->incident[r->incident_count++];
    memset(i, 0, offsetof(NikonLutRingIncident, events));
    i->kind = kind;
    i->why = why;
    i->flag_bits = flag_bits;
    i->lag_frames = lag_frames;
    i->trigger_seq = r->seq;
    i->trigger_ns = virtual_ns;
    i->open = true;
    i->before = r->seq < NIKON_LUT_RING_BEFORE ? (uint32_t)r->seq : NIKON_LUT_RING_BEFORE;
    for (uint32_t k = 0; k < i->before; k++) {
        i->events[k] = r->ring[(r->seq - i->before + k) % NIKON_LUT_RING_EVENTS];
    }
    i->count = i->before;
}

typedef struct NikonLutRingText {
    char *out;
    size_t cap, len;
} NikonLutRingText;

static inline void __attribute__((format(printf, 2, 3)))
nikon_lut_ring_put(NikonLutRingText *t, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    size_t room = t->len < t->cap ? t->cap - t->len : 0;
    int n = vsnprintf(room ? t->out + t->len : NULL, room, format, args);
    va_end(args);
    t->len += n > 0 ? (size_t)n : 0;
}

static inline void nikon_lut_ring_put_event(NikonLutRingText *t, const NikonLutRingEvent *e)
{
    /* source and epoch can be 64-bit hashes, beyond the integers that a
     * JavaScript reader keeps. */
    nikon_lut_ring_put(t, "{\"seq\":%" PRIu64 ",\"ns\":%" PRIu64 ",\"raw\":%" PRIu64
        ",\"lcd\":%" PRIu64 ",\"event\":\"%s\",\"y\":%" PRIu64 ",\"uv\":%" PRIu64
        ",\"w\":%u,\"h\":%u,\"pitch\":%u,\"sub\":%u,\"slot\":%d,\"aux\":%u"
        ",\"source\":\"%" PRIx64 "\",\"epoch\":\"%" PRIx64 "\"}",
        e->seq, e->virtual_ns, e->raw, e->lcd, e->name, e->y, e->uv,
        e->w, e->h, e->pitch, e->sub, e->slot, e->aux, e->source, e->epoch);
}

/* Like snprintf: returns the length without the final NUL. Call it with
 * cap 0 first to learn the size. live = also the newest events of the ring. */
static inline size_t nikon_lut_ring_json(const NikonLutRing *r, char *out, size_t cap,
                                         uint32_t live)
{
    NikonLutRingText t = { .out = out, .cap = cap };
    uint64_t kept = r->seq < NIKON_LUT_RING_EVENTS ? r->seq : NIKON_LUT_RING_EVENTS;
    if (cap) {
        out[0] = '\0';
    }
    nikon_lut_ring_put(&t, "{\"enabled\":%s,\"capacity\":%u,\"events_seen\":%" PRIu64
        ",\"overwritten\":%" PRIu64 ",\"incidents_seen\":%" PRIu64
        ",\"incidents_lost\":%" PRIu64 ",\"uncaptured_events\":%" PRIu64 ",\"incidents\":[",
        r->off ? "false" : "true", NIKON_LUT_RING_EVENTS, r->seq, r->overwritten,
        r->incidents_seen, r->incidents_lost, r->uncaptured);
    for (uint32_t n = 0; n < r->incident_count; n++) {
        const NikonLutRingIncident *i = &r->incident[n];
        nikon_lut_ring_put(&t, "%s{\"kind\":%u,\"why\":%u,\"trigger_seq\":%" PRIu64
            ",\"trigger_ns\":%" PRIu64 ",\"before\":%u,\"merged\":%u,\"open\":%s,\"cut\":%s"
            ",\"flag_bits_merged\":[%s%s%s],\"lag_frames\":%" PRIu64
            ",\"events\":[", n ? "," : "", i->kind, i->why, i->trigger_seq, i->trigger_ns,
            i->before, i->merged, i->open ? "true" : "false", i->cut ? "true" : "false",
            i->flag_bits >> 22 & 1 ? "22" : "", (i->flag_bits >> 22 & 17) == 17 ? "," : "",
            i->flag_bits >> 26 & 1 ? "26" : "", i->lag_frames);
        for (uint32_t k = 0; k < i->count; k++) {
            nikon_lut_ring_put(&t, "%s", k ? "," : "");
            nikon_lut_ring_put_event(&t, &i->events[k]);
        }
        nikon_lut_ring_put(&t, "]}");
    }
    nikon_lut_ring_put(&t, "],\"live\":[");
    live = live > kept ? (uint32_t)kept : live;
    for (uint32_t k = 0; k < live; k++) {
        nikon_lut_ring_put(&t, "%s", k ? "," : "");
        nikon_lut_ring_put_event(&t, &r->ring[(r->seq - live + k) % NIKON_LUT_RING_EVENTS]);
    }
    nikon_lut_ring_put(&t, "]}");
    return t.len;
}

#endif /* NIKON_LUT_RING_H */
