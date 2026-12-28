/*
 * One source cycle per delivered frame (raw-source-pacing-model).
 *
 * The firmware takes a 0x2d48-byte frontend header (pool of 20) at every source
 * event and returns it when that frame's own outputs were reported. In the
 * primary movie route a frame passes receiver -> RAW decoder -> ISP; how long that
 * takes in guest time depends on interrupt latency and so on host speed. A source
 * cycle which ends meanwhile finds the receiver occupied, delivers no frame and
 * leaves one more header queued for good: after 20 of them every other header
 * allocation returns NULL, also the one of a REC start.
 *
 * A sensor never outruns its own receiver. Hold the cycle while the previous input
 * is still in flight, as if the sensor ran slower; the period restarts afterwards.
 * The hold is bounded, so a stalled consumer cannot stop the source clock which
 * stop and mode-change sequences wait for; after a timeout the clock runs freely
 * until that consumer has moved on.
 *
 * The source clock itself can stop and start again while a frame of the old run is
 * still waiting: the ISP was stopped first, nobody will take that frame. The firmware
 * starts the source once more for a last boundary before a mode change and waits for
 * it, so a new run never waits for input of the run before.
 *
 * PHOTO live view has no receiver: the ISP reads the sensor directly. There each
 * source cycle owes one ISP output, produced right after the cycle and not on a
 * second free-running clock, which slipped a whole period every few seconds.
 */
#ifndef NIKON_ZR_SOURCE_PACING_H
#define NIKON_ZR_SOURCE_PACING_H

#define NIKON_SOURCE_PACING_STEP_NS 1000000ull
#define NIKON_SOURCE_PACING_MAX_NS  250000000ull

typedef struct NikonSourcePacing {
    bool enabled, holding, stalled;
    bool output_owed;           /* PHOTO: this source cycle has no ISP output yet */
    unsigned output_retries;
    uint64_t since_ns, holds, steps, timeouts;
} NikonSourcePacing;

/* the source clock was started or stopped: what is in flight belongs to the old run */
static inline void nikon_source_pacing_restart(NikonSourcePacing *p)
{
    p->holding = false;
    p->stalled = p->enabled;    /* free until the consumer is seen idle once */
}

/* true: do not end the source cycle yet, ask again after one step */
static inline bool nikon_source_pacing_hold(NikonSourcePacing *p, bool in_flight, uint64_t now_ns)
{
    if (!p->enabled || !in_flight) { p->holding = p->stalled = false; return false; }
    if (p->stalled) { return false; }
    if (!p->holding) { p->holding = true; p->since_ns = now_ns; p->holds++; }
    if (now_ns - p->since_ns >= NIKON_SOURCE_PACING_MAX_NS) {
        p->holding = false; p->stalled = true; p->timeouts++;
        return false;
    }
    p->steps++;
    return true;
}
#endif
