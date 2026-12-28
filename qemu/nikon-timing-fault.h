/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon ZR / Z9 Deterministic Timing Fault Injector (Opt-In Diagnostic Mode)
 *
 * Reproduces timing collisions between RAW producer, DSP LUT completion,
 * Engine 1548 scanout, and framebuffer ACK notification using a deterministic
 * SplitMix64 PRNG seed. Never injects artificial black frames; only perturbs
 * engine latencies and phase relationships when explicitly enabled.
 *
 * Disabled by default (enabled=false -> exact stock timing, zero deviation).
 */
#ifndef NIKON_TIMING_FAULT_H
#define NIKON_TIMING_FAULT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define NIKON_TF_MAX_DELAY_NS UINT64_C(250000000) /* cap at 250ms to prevent stalls */
#define NIKON_TF_MAX_STALL_NS UINT64_C(400000000)

typedef struct NikonTimingFaultState {
    bool enabled;
    uint64_t seed;
    uint64_t rng_state;

    /* Configurable experimental latency/jitter parameters (nanoseconds) */
    uint64_t dsp_lut_delay_ns;   /* extra fixed delay for DSP LUT completion */
    uint64_t dsp_lut_jitter_ns;  /* uniform [0..jitter] added to DSP LUT */
    uint64_t scanout_jitter_ns;  /* signed [-jitter/2..+jitter/2] on scanout period */
    uint64_t fb_ack_delay_ns;    /* delay before scanout ACK pending/IRQ fires */
    uint64_t raw_jitter_ns;      /* signed [-jitter/2..+jitter/2] on RAW tick */
    int64_t  phase_shift_ns;     /* one-shot initial phase offset on scanout arm */

    /* Aimed faults. They hit preview LUT requests first .. first + count - 1
     * (count 0: every one from first on), every: only each n-th of them. They use
     * no random numbers. */
    uint64_t fault_first, fault_count, fault_every;
    uint64_t dsp_stall_ns;       /* the DSP starts the job that much later; the
                                  * firmware waits for it, the scaler goes on */
    uint64_t handover_stall_ns;  /* after completion the LCD keeps its picture that
                                  * long, whatever address the firmware writes */
    unsigned dsp_target;         /* completion against the next scan, NIKON_TF_* */
    uint64_t dsp_target_offset_ns;
    unsigned dsp_reset;          /* DSP state lost before completion; 1: the reply
                                  * still comes, 2: it does not */
    unsigned recycle_plane;      /* 1: Y, 2: UV of the finished picture is reused */

    /* Telemetry */
    uint64_t prng_steps;
    uint64_t dsp_delays_injected;
    uint64_t scanout_jitters_injected;
    uint64_t ack_delays_injected;
    uint64_t raw_jitters_injected;
    bool phase_shift_applied;
    uint64_t targets_applied, targets_missed, resets_injected, recycles_injected;
    uint64_t dsp_stalls_injected, handover_stalls_injected;
} NikonTimingFaultState;

enum { NIKON_TF_NONE, NIKON_TF_BEFORE, NIKON_TF_AT, NIKON_TF_AFTER };

static inline void nikon_tf_reset(NikonTimingFaultState *tf)
{
    memset(tf, 0, sizeof(*tf));
}

static inline void nikon_tf_reseed(NikonTimingFaultState *tf, uint64_t seed)
{
    tf->seed = seed;
    tf->rng_state = seed ? seed : UINT64_C(0x9e3779b97f4a7c15);
    tf->prng_steps = 0;
    tf->phase_shift_applied = false;
}

static inline uint64_t nikon_tf_next_u64(NikonTimingFaultState *tf)
{
    /* SplitMix64: fast, deterministic, statistically strong */
    uint64_t z = (tf->rng_state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    tf->prng_steps++;
    return z ^ (z >> 31);
}

static inline uint64_t nikon_tf_clamp_ns(uint64_t v)
{
    return v > NIKON_TF_MAX_DELAY_NS ? NIKON_TF_MAX_DELAY_NS : v;
}

/* Compute DSP LUT completion delay (base_ns + fixed + deterministic jitter). */
static inline uint64_t nikon_tf_dsp_lut_delay(NikonTimingFaultState *tf,
                                              uint64_t base_ns)
{
    if (!tf->enabled || (!tf->dsp_lut_delay_ns && !tf->dsp_lut_jitter_ns)) {
        return base_ns;
    }
    uint64_t extra = tf->dsp_lut_delay_ns;
    if (tf->dsp_lut_jitter_ns) {
        extra += nikon_tf_next_u64(tf) % (tf->dsp_lut_jitter_ns + 1u);
    }
    tf->dsp_delays_injected++;
    return base_ns + nikon_tf_clamp_ns(extra);
}

/* Compute perturbed Engine 1548 scanout period (always >= 1ms). */
static inline uint64_t nikon_tf_scanout_period(NikonTimingFaultState *tf,
                                               uint64_t base_period_ns)
{
    if (!tf->enabled) {
        return base_period_ns;
    }
    int64_t delta = 0;
    if (tf->phase_shift_ns && !tf->phase_shift_applied) {
        delta += tf->phase_shift_ns;
        tf->phase_shift_applied = true;
    }
    if (tf->scanout_jitter_ns) {
        uint64_t span = tf->scanout_jitter_ns;
        int64_t half = (int64_t)(span / 2u);
        delta += (int64_t)(nikon_tf_next_u64(tf) % (span + 1u)) - half;
        tf->scanout_jitters_injected++;
    }
    int64_t res = (int64_t)base_period_ns + delta;
    if (res < 1000000LL) {
        res = 1000000LL;
    }
    return (uint64_t)res;
}

/* Compute perturbed RAW producer tick period (always >= 1ms). */
static inline uint64_t nikon_tf_raw_period(NikonTimingFaultState *tf,
                                           uint64_t base_period_ns)
{
    if (!tf->enabled || !tf->raw_jitter_ns) {
        return base_period_ns;
    }
    uint64_t span = tf->raw_jitter_ns;
    int64_t half = (int64_t)(span / 2u);
    int64_t delta = (int64_t)(nikon_tf_next_u64(tf) % (span + 1u)) - half;
    tf->raw_jitters_injected++;
    int64_t res = (int64_t)base_period_ns + delta;
    if (res < 1000000LL) {
        res = 1000000LL;
    }
    return (uint64_t)res;
}

/* Compute framebuffer ACK delay (0 means immediate ACK at scanout tick). */
static inline uint64_t nikon_tf_fb_ack_delay(NikonTimingFaultState *tf)
{
    if (!tf->enabled || !tf->fb_ack_delay_ns) {
        return 0;
    }
    tf->ack_delays_injected++;
    return nikon_tf_clamp_ns(tf->fb_ack_delay_ns);
}

static inline bool nikon_tf_hits(const NikonTimingFaultState *tf, uint64_t request)
{
    return tf->enabled && request >= tf->fault_first &&
        (!tf->fault_count || request - tf->fault_first < tf->fault_count) &&
        (tf->fault_every < 2 || (request - tf->fault_first) % tf->fault_every == 0);
}

/* Extra time of one hit request, 0 when nothing is injected. */
static inline uint64_t nikon_tf_dsp_stall(NikonTimingFaultState *tf, uint64_t request)
{
    if (!tf->dsp_stall_ns || !nikon_tf_hits(tf, request)) {
        return 0;
    }
    tf->dsp_stalls_injected++;
    return tf->dsp_stall_ns;
}

/* Aim a completion planned for done_ns at a scan, scan_ns < 0: none is armed.
 * The next scan that can still be met is used; a completion is never moved
 * before earliest_ns. BEFORE and AFTER keep at least 1 ns of distance. AT has
 * the time of the scan itself: the scan, armed earlier, runs first. */
static inline uint64_t nikon_tf_aim(NikonTimingFaultState *tf, uint64_t request,
                                    uint64_t earliest_ns, uint64_t done_ns,
                                    int64_t scan_ns, uint64_t scan_period_ns)
{
    if (tf->dsp_target == NIKON_TF_NONE || !nikon_tf_hits(tf, request)) {
        return done_ns;
    }
    if (scan_ns < 0 || !scan_period_ns) {
        tf->targets_missed++;
        return done_ns;
    }
    uint64_t offset = tf->dsp_target_offset_ns ? tf->dsp_target_offset_ns : 1;
    uint64_t at = (uint64_t)scan_ns;
    uint64_t before = tf->dsp_target == NIKON_TF_BEFORE ? offset : 0;
    while (at < earliest_ns + before) {
        at += scan_period_ns;
    }
    tf->targets_applied++;
    return tf->dsp_target == NIKON_TF_AFTER ? at + offset : at - before;
}

/* Parse comma-separated key=value config string:
 *   "off" / "reset" -> disables all experimental deviations cleanly
 *   "seed=42,dsp_lut_delay_ns=8000000,scanout_jitter_ns=4000000,fb_ack_delay_ns=2000000"
 * Returns true if parsed cleanly.
 */
static inline bool nikon_tf_parse_config(NikonTimingFaultState *tf, const char *cfg)
{
    if (!cfg || !*cfg || strcmp(cfg, "off") == 0 || strcmp(cfg, "reset") == 0 ||
        strcmp(cfg, "0") == 0) {
        nikon_tf_reset(tf);
        return true;
    }
    NikonTimingFaultState next;
    memset(&next, 0, sizeof(next));
    next.enabled = true;
    next.fault_first = next.fault_count = 1;
    uint64_t seed = 1;

    const char *p = cfg;
    while (*p) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *eq = strchr(p, '=');
        const char *comma = strchr(p, ',');
        if (!eq || (comma && eq > comma)) {
            return false;
        }
        size_t klen = (size_t)(eq - p);
        const char *vstr = eq + 1;
        if (klen == 10 && strncmp(p, "dsp_target", 10) == 0) {
            static const char *const names[] = { "none", "before", "at", "after" };
            size_t vlen = comma ? (size_t)(comma - vstr) : strlen(vstr);
            unsigned i = 0;
            while (i < 4 && (strlen(names[i]) != vlen || strncmp(vstr, names[i], vlen))) {
                i++;
            }
            if (i == 4) {
                return false;
            }
            next.dsp_target = i;
            p = comma ? comma + 1 : vstr + vlen;
            continue;
        }
        char *endp = NULL;
        long long sval = strtoll(vstr, &endp, 0);
        if (endp == vstr || (*endp != '\0' && *endp != ',' && *endp != ' ')) {
            return false;
        }
        uint64_t uval = sval < 0 ? 0 : (uint64_t)sval;
        if (klen == 4 && strncmp(p, "seed", 4) == 0) {
            seed = uval;
        } else if (klen == 7 && strncmp(p, "enabled", 7) == 0) {
            next.enabled = (uval != 0);
        } else if (klen == 16 && strncmp(p, "dsp_lut_delay_ns", 16) == 0) {
            next.dsp_lut_delay_ns = nikon_tf_clamp_ns(uval);
        } else if (klen == 17 && strncmp(p, "dsp_lut_jitter_ns", 17) == 0) {
            next.dsp_lut_jitter_ns = nikon_tf_clamp_ns(uval);
        } else if (klen == 17 && strncmp(p, "scanout_jitter_ns", 17) == 0) {
            next.scanout_jitter_ns = nikon_tf_clamp_ns(uval);
        } else if (klen == 15 && strncmp(p, "fb_ack_delay_ns", 15) == 0) {
            next.fb_ack_delay_ns = nikon_tf_clamp_ns(uval);
        } else if (klen == 13 && strncmp(p, "raw_jitter_ns", 13) == 0) {
            next.raw_jitter_ns = nikon_tf_clamp_ns(uval);
        } else if (klen == 14 && strncmp(p, "phase_shift_ns", 14) == 0) {
            if (sval > (long long)NIKON_TF_MAX_DELAY_NS) {
                sval = (long long)NIKON_TF_MAX_DELAY_NS;
            } else if (sval < -(long long)NIKON_TF_MAX_DELAY_NS) {
                sval = -(long long)NIKON_TF_MAX_DELAY_NS;
            }
            next.phase_shift_ns = (int64_t)sval;
        } else if (klen == 11 && strncmp(p, "fault_first", 11) == 0) {
            next.fault_first = uval;
        } else if (klen == 11 && strncmp(p, "fault_count", 11) == 0) {
            next.fault_count = uval;
        } else if (klen == 11 && strncmp(p, "fault_every", 11) == 0) {
            next.fault_every = uval;
        } else if (klen == 12 && strncmp(p, "dsp_stall_ns", 12) == 0 && uval <= NIKON_TF_MAX_STALL_NS) {
            next.dsp_stall_ns = uval;
        } else if (klen == 17 && strncmp(p, "handover_stall_ns", 17) == 0 && uval <= NIKON_TF_MAX_STALL_NS) {
            next.handover_stall_ns = uval;
        } else if (klen == 20 && strncmp(p, "dsp_target_offset_ns", 20) == 0) {
            next.dsp_target_offset_ns = nikon_tf_clamp_ns(uval);
        } else if (klen == 9 && strncmp(p, "dsp_reset", 9) == 0 && uval <= 2) {
            next.dsp_reset = (unsigned)uval;
        } else if (klen == 13 && strncmp(p, "recycle_plane", 13) == 0 && uval <= 2) {
            next.recycle_plane = (unsigned)uval;
        } else {
            return false;
        }
        p = comma ? comma + 1 : endp;
    }

    *tf = next;
    nikon_tf_reseed(tf, seed);
    return true;
}

#endif /* NIKON_TIMING_FAULT_H */
