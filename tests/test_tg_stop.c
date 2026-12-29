/* SPDX-License-Identifier: GPL-2.0-or-later
 * Stop of the timing generator: "stop reached" comes at the end of the frame. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct { int64_t expire; bool pending; } QEMUTimer;
typedef struct NikonZ9State {
    uint32_t event_global0_pending;
    uint64_t event_stop_notifications;
    QEMUTimer *event_stop_timer;
} NikonZ9State;
enum { QEMU_CLOCK_VIRTUAL };
static int64_t now;
static unsigned updates;
static int64_t qemu_clock_get_ns(int clock) { (void)clock; return now; }
static void timer_mod(QEMUTimer *t, int64_t when) { t->expire = when; t->pending = true; }
static void timer_del(QEMUTimer *t) { t->pending = false; }
static void event_global0_update_irq(NikonZ9State *s) { (void)s; updates++; }
#include "../qemu/nikon-zr-tg-stop.h"

static QEMUTimer timer;
static NikonZ9State state = { .event_stop_timer = &timer };

static void advance(int64_t to)
{
    now = to;
    if (timer.pending && timer.expire <= now) {
        timer.pending = false;
        event_stop_expire(&state);
    }
}

int main(void)
{
    /* Stop 1 ms into a frame of 33 ms: nothing until the frame is over. */
    now = 1000000;
    event_stop_request(&state, 33000000);
    assert(!state.event_global0_pending && !updates);
    advance(32999999);
    assert(!state.event_global0_pending);
    advance(33000000);
    assert(state.event_global0_pending == 0x40000 && updates == 1);
    advance(99000000);
    assert(state.event_stop_notifications == 1);
    /* No frame is running: nothing to wait for. */
    state.event_global0_pending = 0;
    event_stop_request(&state, 0);
    assert(state.event_global0_pending == 0x40000 && updates == 2);
    /* Started again before the end of the frame: no report. */
    state.event_global0_pending = 0;
    event_stop_request(&state, now + 33000000);
    event_stop_cancel(&state);
    advance(now + 66000000);
    assert(!state.event_global0_pending && updates == 2);
    return 0;
}
