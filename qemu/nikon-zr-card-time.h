/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * CFexpress host latency kept out of guest time (zr-card-guest-time=on).
 *
 * The NVMe model completes a command when the HOST disk is done, while virtual
 * time goes on (icount, sleep=off). A busy host disk therefore looked like a
 * slow card: the firmware's RAW packet ring filled up and it ended the take
 * with "Recording interrupted". The microSD model writes synchronously and
 * never had this.
 *
 * A virtual timer looks at the card's requests. When one is still open, the
 * vCPUs and the virtual clock pause until the host has finished it. The main
 * loop looks again and again and serves QMP meanwhile: blk_drain here held the
 * BQL for as long as one host write took, tens of seconds on a busy disk.
 * The pause starts one main loop turn after the look; the guest time that
 * passed in between is reported as slip.
 * No data, status or order changes, and nothing is acknowledged early. A card
 * that is meant to be slow has to say so in guest time (zr-sd-fault slow).
 * What the host cost is reported, not hidden: zr-card-host-state.
 */
#ifndef NIKON_ZR_CARD_TIME_H
#define NIKON_ZR_CARD_TIME_H

#include "block/block_int-common.h"
#include "system/block-backend.h"
#include "system/cpus.h"
#include "system/runstate.h"

#define ZR_CARD_TIME_TICK_NS 500000
#define ZR_CARD_TIME_SPIN_NS 1000000    /* look every loop turn this long, then once per ms */

typedef struct ZRCardTime {
    QEMUTimer *timer;       /* virtual: is a request open? */
    QEMUTimer *hold;        /* host time, main loop: pause, wait, go on */
    bool enabled, holding;
    int64_t seen_ns, start_ns;
    uint64_t waits, wait_ns, longest_ns, slip_ns;
} ZRCardTime;

static ZRCardTime zr_card_time;

static bool zr_card_time_open(ZRCardTime *t)
{
    BlockBackend *blk = t->enabled ? blk_by_name("card") : NULL;
    BlockDriverState *bs = blk ? blk_bs(blk) : NULL;
    if (bs && zr_card_cache && zr_card_cache->bs == bs) {
        return zr_card_cache->requests;     /* not the write-back behind them */
    }
    return bs && qatomic_read(&bs->in_flight);
}

static void zr_card_time_tick(void *opaque)
{
    ZRCardTime *t = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (!zr_card_time_open(t)) {
        timer_mod(t->timer, now + ZR_CARD_TIME_TICK_NS);
        return;
    }
    /* This may be the vCPU thread, which cannot wait for its own pause. */
    t->seen_ns = now;
    timer_mod(t->hold, qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
}

static void zr_card_time_hold(void *opaque)
{
    ZRCardTime *t = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (zr_card_time_open(t)) {
        if (!t->holding) {
            t->holding = true;
            t->start_ns = now;
            t->waits++;
        }
        if (runstate_is_running()) {
            pause_all_vcpus();          /* also after a "cont" meanwhile */
            t->slip_ns = MAX(t->slip_ns, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->seen_ns);
        }
        timer_mod(t->hold, now - t->start_ns < ZR_CARD_TIME_SPIN_NS ? now : now + SCALE_MS);
        return;
    }
    if (t->holding) {
        uint64_t took = now - t->start_ns;
        t->holding = false;
        t->wait_ns += took;
        t->longest_ns = MAX(t->longest_ns, took);
        resume_all_vcpus();             /* does nothing in a stopped VM, "cont" resumes it */
    }
    timer_mod(t->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ZR_CARD_TIME_TICK_NS);
}

static bool get_zr_card_guest_time(Object *obj, Error **errp)
{
    return zr_card_time.enabled;
}

static void set_zr_card_guest_time(Object *obj, bool value, Error **errp)
{
    zr_card_time.enabled = value;       /* also at run time, for A/B */
}

static void zr_card_time_init(void)
{
    ZRCardTime *t = &zr_card_time;
    t->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, zr_card_time_tick, t);
    t->hold = timer_new_ns(QEMU_CLOCK_REALTIME, zr_card_time_hold, t);
    timer_mod(t->timer, ZR_CARD_TIME_TICK_NS);
}

static char *get_zr_card_host_state(Object *obj, Error **errp)
{
    ZRCardTime *t = &zr_card_time;
    return g_strdup_printf("{\"enabled\":%s,\"waits\":%" PRIu64 ",\"wait_ms\":%.1f,\"longest_ms\":%.1f,"
                           "\"slip_us\":%.1f,\"holding\":%s,\"holding_ms\":%" PRId64 "}",
                           t->enabled ? "true" : "false", t->waits, t->wait_ns / 1e6, t->longest_ns / 1e6,
                           t->slip_ns / 1e3, t->holding ? "true" : "false",
                           t->holding ? (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t->start_ns) / SCALE_MS : 0);
}

#endif
