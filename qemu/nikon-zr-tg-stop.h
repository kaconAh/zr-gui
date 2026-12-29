/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stop of the timing generator at 0x15080014 bit 0.
 *
 * It stops at the end of the frame it is in, then the link reports "stop
 * reached" (status bit 18). 0x4135f370 of C2.00 writes the stop right after a
 * vertical sync and waits up to 150 ms for that bit. The time matters: at the
 * end of a photo the capture task waits here while the sequencer takes note of
 * the start of the readout. With an answer in the same moment the "done" came
 * before the "started", and the sequencer waited 3 s for another one. */
#define EVENT_STOP_REACHED 0x40000

static void event_stop_expire(void *opaque)
{
    NikonZ9State *s = opaque;
    s->event_global0_pending |= EVENT_STOP_REACHED;
    s->event_stop_notifications++;
    event_global0_update_irq(s);
}

/* frame_end: virtual time at which the running frame ends, 0 when there is none. */
static void event_stop_request(NikonZ9State *s, int64_t frame_end)
{
    if (s->event_stop_timer && frame_end > qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
        timer_mod(s->event_stop_timer, frame_end);
    } else {
        event_stop_expire(s);
    }
}

/* Started again before the end of the frame: it never stopped. */
static void event_stop_cancel(NikonZ9State *s)
{
    if (s->event_stop_timer) {
        timer_del(s->event_stop_timer);
    }
}
