/* SPDX-License-Identifier: GPL-2.0-or-later
 * SMPTE 12M-1 Linear Timecode (LTC) biphase-mark generator & reference decoder
 * (OPT-IN EXPERIMENTAL).
 *
 * Interface boundary (ZR C2.00):
 *   CONFIRMED:
 *     - SMPTE 12M-1 80-bit LTC frame format (BCD HH:MM:SS:FF, drop-frame bit,
 *       biphase-mark polarity correction bit, 16-bit sync word 0xBFFC) and
 *       biphase-mark (Manchester) audio modulation.
 *     - 48 kHz stereo PCM audio input path into serial5-pcm-selfdrive
 *       (zr-audio-sim in nikon-z9-lab.c).
 *
 *   OPT-IN EXPERIMENTAL (modeled here; OFF by default):
 *     - Synthetic LTC audio waveform generator (23.976 / 24 / 25 / 29.97 DF /
 *       29.97 NDF / 30 fps) with configurable start TC, ppm clock drift,
 *       signal level, channel routing, and mute/dropout injection.
 *     - Reference biphase-mark LTC decoder covering lock acquisition, loss &
 *       recovery of sync, and ppm drift measurement for deterministic testing.
 *
 *   UNMODELLED (requires physical camera capture):
 *     - Vendor DSP core1b LTC demodulation mailbox commands/replies and 3.5 mm
 *       LTC jack-detect GPIO/ADC state. Vendor DSP code is not executed in
 *       QEMU, so feeding LTC audio here does not by itself prove firmware LTC
 *       OSD lock without a physical camera DSP mailbox capture.
 */
#ifndef NIKON_ZR_LTC_H
#define NIKON_ZR_LTC_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZR_LTC_BITS_PER_FRAME 80u
#define ZR_LTC_SYNC_WORD      0xBFFCu /* bits 64..79 LSB-first: 0011 1111 1111 1101 */

typedef enum ZrLtcRate {
    ZR_LTC_23_976 = 0,
    ZR_LTC_24,
    ZR_LTC_25,
    ZR_LTC_29_97_DF,
    ZR_LTC_29_97_NDF,
    ZR_LTC_30,
    ZR_LTC_RATE_COUNT
} ZrLtcRate;

typedef struct ZrLtcRateSpec {
    const char *name;
    uint32_t nominal_fps; /* 24, 25, or 30 */
    uint32_t fps_num;     /* exact frame rate numerator */
    uint32_t fps_den;     /* exact frame rate denominator */
    bool drop_frame;
} ZrLtcRateSpec;

static const ZrLtcRateSpec zr_ltc_rate_specs[ZR_LTC_RATE_COUNT] = {
    { "23.976",  24, 24000, 1001, false },
    { "24",      24,    24,    1, false },
    { "25",      25,    25,    1, false },
    { "29.97df", 30, 30000, 1001, true  },
    { "29.97",   30, 30000, 1001, false },
    { "30",      30,    30,    1, false },
};

typedef struct ZrLtcTimecode {
    uint8_t hours;   /* 0..23 */
    uint8_t minutes; /* 0..59 */
    uint8_t seconds; /* 0..59 */
    uint8_t frames;  /* 0..nominal_fps-1 */
    bool drop_frame;
    bool color_frame;
} ZrLtcTimecode;

typedef enum ZrLtcChannel {
    ZR_LTC_CH_LEFT = 0,
    ZR_LTC_CH_RIGHT = 1,
    ZR_LTC_CH_BOTH = 2,
} ZrLtcChannel;

static inline bool zr_ltc_tc_valid(const ZrLtcTimecode *tc, ZrLtcRate rate)
{
    if (!tc || rate >= ZR_LTC_RATE_COUNT) {
        return false;
    }
    const ZrLtcRateSpec *sp = &zr_ltc_rate_specs[rate];
    if (tc->hours >= 24 || tc->minutes >= 60 || tc->seconds >= 60 ||
        tc->frames >= sp->nominal_fps) {
        return false;
    }
    if (sp->drop_frame && (tc->minutes % 10 != 0) && tc->seconds == 0 &&
        tc->frames < 2) {
        return false;
    }
    return true;
}

static inline void zr_ltc_tc_advance(ZrLtcTimecode *tc, ZrLtcRate rate)
{
    const ZrLtcRateSpec *sp = &zr_ltc_rate_specs[rate];
    tc->drop_frame = sp->drop_frame;
    tc->frames++;
    if (tc->frames >= sp->nominal_fps) {
        tc->frames = 0;
        tc->seconds++;
        if (tc->seconds >= 60) {
            tc->seconds = 0;
            tc->minutes++;
            if (tc->minutes >= 60) {
                tc->minutes = 0;
                tc->hours = (uint8_t)((tc->hours + 1) % 24);
            }
            if (sp->drop_frame && (tc->minutes % 10 != 0)) {
                tc->frames = 2; /* SMPTE 29.97 DF skips frames 00 and 01 */
            }
        }
    }
}

static inline bool zr_ltc_tc_equal(const ZrLtcTimecode *a, const ZrLtcTimecode *b)
{
    return a->hours == b->hours && a->minutes == b->minutes &&
           a->seconds == b->seconds && a->frames == b->frames &&
           a->drop_frame == b->drop_frame;
}

static inline bool zr_ltc_tc_is_next(const ZrLtcTimecode *prev,
                                     const ZrLtcTimecode *cur, ZrLtcRate rate)
{
    ZrLtcTimecode expected = *prev;
    zr_ltc_tc_advance(&expected, rate);
    return zr_ltc_tc_equal(&expected, cur);
}

/* Encode SMPTE 12M-1 80-bit LTC frame into bits[0..79] (each 0 or 1). */
static inline void zr_ltc_encode_frame(const ZrLtcTimecode *tc, ZrLtcRate rate,
                                       uint8_t bits[ZR_LTC_BITS_PER_FRAME])
{
    const ZrLtcRateSpec *sp = &zr_ltc_rate_specs[rate];
    memset(bits, 0, ZR_LTC_BITS_PER_FRAME);

    uint8_t fu = tc->frames % 10, ft = tc->frames / 10;
    uint8_t su = tc->seconds % 10, st = tc->seconds / 10;
    uint8_t mu = tc->minutes % 10, mt = tc->minutes / 10;
    uint8_t hu = tc->hours % 10, ht = tc->hours / 10;

    for (unsigned i = 0; i < 4; i++) { bits[0 + i]  = (fu >> i) & 1; }
    for (unsigned i = 0; i < 2; i++) { bits[8 + i]  = (ft >> i) & 1; }
    bits[10] = sp->drop_frame ? 1 : 0;
    bits[11] = tc->color_frame ? 1 : 0;

    for (unsigned i = 0; i < 4; i++) { bits[16 + i] = (su >> i) & 1; }
    for (unsigned i = 0; i < 3; i++) { bits[24 + i] = (st >> i) & 1; }

    for (unsigned i = 0; i < 4; i++) { bits[32 + i] = (mu >> i) & 1; }
    for (unsigned i = 0; i < 3; i++) { bits[40 + i] = (mt >> i) & 1; }

    for (unsigned i = 0; i < 4; i++) { bits[48 + i] = (hu >> i) & 1; }
    for (unsigned i = 0; i < 2; i++) { bits[56 + i] = (ht >> i) & 1; }

    for (unsigned i = 0; i < 16; i++) {
        bits[64 + i] = (ZR_LTC_SYNC_WORD >> i) & 1;
    }

    /* Biphase-mark polarity correction bit ensures an even number of 0-bits
     * (equivalently an even number of 1-bits, since 80 is even) per frame:
     * bit 59 for 25 fps (EBU), bit 27 for 24/29.97/30 fps (SMPTE). */
    unsigned parity_bit = (sp->nominal_fps == 25) ? 59u : 27u;
    unsigned ones = 0;
    for (unsigned i = 0; i < ZR_LTC_BITS_PER_FRAME; i++) {
        ones += bits[i];
    }
    bits[parity_bit] = (uint8_t)(ones & 1u);
}

static inline bool zr_ltc_decode_bits(const uint8_t bits[ZR_LTC_BITS_PER_FRAME],
                                      ZrLtcTimecode *out)
{
    uint16_t sync = 0;
    for (unsigned i = 0; i < 16; i++) {
        sync |= (uint16_t)(bits[64 + i] & 1u) << i;
    }
    if (sync != ZR_LTC_SYNC_WORD) {
        return false;
    }
    uint8_t fu = (uint8_t)(bits[0] | (bits[1] << 1) | (bits[2] << 2) | (bits[3] << 3));
    uint8_t ft = (uint8_t)(bits[8] | (bits[9] << 1));
    uint8_t su = (uint8_t)(bits[16] | (bits[17] << 1) | (bits[18] << 2) | (bits[19] << 3));
    uint8_t st = (uint8_t)(bits[24] | (bits[25] << 1) | (bits[26] << 2));
    uint8_t mu = (uint8_t)(bits[32] | (bits[33] << 1) | (bits[34] << 2) | (bits[35] << 3));
    uint8_t mt = (uint8_t)(bits[40] | (bits[41] << 1) | (bits[42] << 2));
    uint8_t hu = (uint8_t)(bits[48] | (bits[49] << 1) | (bits[50] << 2) | (bits[51] << 3));
    uint8_t ht = (uint8_t)(bits[56] | (bits[57] << 1));

    if (fu > 9 || su > 9 || mu > 9 || hu > 9) {
        return false;
    }
    ZrLtcTimecode tc;
    tc.frames = (uint8_t)(ft * 10 + fu);
    tc.seconds = (uint8_t)(st * 10 + su);
    tc.minutes = (uint8_t)(mt * 10 + mu);
    tc.hours = (uint8_t)(ht * 10 + hu);
    tc.drop_frame = bits[10] != 0;
    tc.color_frame = bits[11] != 0;
    if (tc.hours >= 24 || tc.minutes >= 60 || tc.seconds >= 60 || tc.frames >= 30) {
        return false;
    }
    *out = tc;
    return true;
}

/* ---- Biphase-mark LTC audio generator ----------------------------------- */

typedef struct ZrLtcGenerator {
    bool enabled;
    ZrLtcRate rate;
    uint32_t sample_rate;
    ZrLtcTimecode tc;
    double level_db;
    double drift_ppm; /* clock offset in ppm (+ faster, - slower) */
    bool muted;       /* true = output silence (injects LTC signal loss) */
    ZrLtcChannel channel;

    /* Internal waveform synthesis state */
    uint8_t bits[ZR_LTC_BITS_PER_FRAME];
    uint32_t bit_index;
    double bit_phase; /* [0.0, 1.0) within current bit cell */
    bool mid_flipped;
    int8_t polarity;  /* +1 or -1 */
    uint64_t frames_generated;
    uint64_t samples_generated;
} ZrLtcGenerator;

static inline double zr_ltc_bits_per_sec(ZrLtcRate rate, double drift_ppm)
{
    const ZrLtcRateSpec *sp = &zr_ltc_rate_specs[rate];
    double fps = (double)sp->fps_num / (double)sp->fps_den;
    return fps * (double)ZR_LTC_BITS_PER_FRAME * (1.0 + drift_ppm * 1e-6);
}

static inline void zr_ltc_gen_init(ZrLtcGenerator *g)
{
    memset(g, 0, sizeof(*g));
    g->enabled = false;
    g->rate = ZR_LTC_25;
    g->sample_rate = 48000;
    g->tc.hours = 10;
    g->tc.minutes = 0;
    g->tc.seconds = 0;
    g->tc.frames = 0;
    g->tc.drop_frame = false;
    g->level_db = -12.0;
    g->drift_ppm = 0.0;
    g->muted = false;
    g->channel = ZR_LTC_CH_LEFT;
    g->polarity = 1;
    zr_ltc_encode_frame(&g->tc, g->rate, g->bits);
}

static inline void zr_ltc_gen_set_tc(ZrLtcGenerator *g, ZrLtcRate rate,
                                     uint8_t h, uint8_t m, uint8_t s, uint8_t f)
{
    g->rate = rate;
    g->tc.hours = h;
    g->tc.minutes = m;
    g->tc.seconds = s;
    g->tc.frames = f;
    g->tc.drop_frame = zr_ltc_rate_specs[rate].drop_frame;
    g->tc.color_frame = false;
    g->bit_index = 0;
    g->bit_phase = 0.0;
    g->mid_flipped = false;
    g->polarity = 1;
    zr_ltc_encode_frame(&g->tc, g->rate, g->bits);
}

/* Produce one stereo sample pair in [-1.0, 1.0]. */
static inline void zr_ltc_gen_sample(ZrLtcGenerator *g, double out_lr[2])
{
    out_lr[0] = 0.0;
    out_lr[1] = 0.0;
    if (!g || !g->enabled || !g->sample_rate) {
        return;
    }
    double step = zr_ltc_bits_per_sec(g->rate, g->drift_ppm) / (double)g->sample_rate;
    g->samples_generated++;

    /* Advance biphase-mark clock even while muted so TC stays continuous on recovery */
    if (!g->mid_flipped && g->bit_phase >= 0.5) {
        g->mid_flipped = true;
        if (g->bits[g->bit_index]) {
            g->polarity = (int8_t)-g->polarity;
        }
    }
    double val = 0.0;
    if (!g->muted) {
        double amp = pow(10.0, g->level_db / 20.0);
        if (amp > 1.0) {
            amp = 1.0;
        }
        val = (double)g->polarity * amp;
    }
    if (g->channel == ZR_LTC_CH_LEFT || g->channel == ZR_LTC_CH_BOTH) {
        out_lr[0] = val;
    }
    if (g->channel == ZR_LTC_CH_RIGHT || g->channel == ZR_LTC_CH_BOTH) {
        out_lr[1] = val;
    }

    g->bit_phase += step;
    if (g->bit_phase >= 1.0) {
        g->bit_phase -= 1.0;
        g->mid_flipped = false;
        g->polarity = (int8_t)-g->polarity; /* mandatory bit-boundary transition */
        g->bit_index++;
        if (g->bit_index >= ZR_LTC_BITS_PER_FRAME) {
            g->bit_index = 0;
            g->frames_generated++;
            zr_ltc_tc_advance(&g->tc, g->rate);
            zr_ltc_encode_frame(&g->tc, g->rate, g->bits);
        }
    }
}

/* ---- Reference biphase-mark LTC decoder --------------------------------- */

typedef enum ZrLtcLockState {
    ZR_LTC_UNLOCKED = 0,
    ZR_LTC_ACQUIRING,
    ZR_LTC_LOCKED,
    ZR_LTC_LOST,
} ZrLtcLockState;

typedef struct ZrLtcDecoder {
    ZrLtcRate expected_rate;
    uint32_t sample_rate;
    uint32_t lock_threshold;      /* consecutive sequential frames to lock */
    uint32_t loss_timeout_frames; /* missing frame periods before LOST */

    /* Edge & BMC tracking */
    int8_t last_sign;
    uint64_t sample_pos;
    uint64_t last_edge_pos;
    bool have_edge;
    bool awaiting_second_half;
    double est_bit_samples; /* adaptive bit-cell duration in samples */

    /* 80-bit shift register */
    uint8_t shift[ZR_LTC_BITS_PER_FRAME];
    uint32_t bits_seen;

    /* Lock state & telemetry */
    ZrLtcLockState state;
    ZrLtcTimecode last_tc;
    bool have_tc;
    uint32_t consecutive_valid;
    uint64_t last_frame_sample;
    uint64_t span_start_sample;
    uint64_t span_frames;
    double est_frame_samples;
    double measured_drift_ppm;
    uint64_t frames_decoded;
    uint64_t lock_events;
    uint64_t loss_events;
    uint64_t relock_events;
} ZrLtcDecoder;

static inline void zr_ltc_dec_init(ZrLtcDecoder *d, ZrLtcRate expected_rate,
                                   uint32_t sample_rate)
{
    memset(d, 0, sizeof(*d));
    d->expected_rate = expected_rate;
    d->sample_rate = sample_rate ? sample_rate : 48000;
    d->lock_threshold = 3;
    d->loss_timeout_frames = 3;
    d->est_bit_samples = (double)d->sample_rate /
                         zr_ltc_bits_per_sec(expected_rate, 0.0);
    d->est_frame_samples = d->est_bit_samples * (double)ZR_LTC_BITS_PER_FRAME;
    d->state = ZR_LTC_UNLOCKED;
}

static inline void zr_ltc_dec_push_bit(ZrLtcDecoder *d, uint8_t bit)
{
    memmove(d->shift, d->shift + 1, ZR_LTC_BITS_PER_FRAME - 1);
    d->shift[ZR_LTC_BITS_PER_FRAME - 1] = bit & 1u;
    if (d->bits_seen < ZR_LTC_BITS_PER_FRAME) {
        d->bits_seen++;
        return;
    }
    ZrLtcTimecode tc;
    if (!zr_ltc_decode_bits(d->shift, &tc) ||
        !zr_ltc_tc_valid(&tc, d->expected_rate)) {
        return;
    }
    d->frames_decoded++;
    if (d->have_tc && zr_ltc_tc_is_next(&d->last_tc, &tc, d->expected_rate)) {
        d->consecutive_valid++;
        if (d->last_frame_sample > 0 && d->sample_pos > d->last_frame_sample) {
            double meas = (double)(d->sample_pos - d->last_frame_sample);
            double nom = (double)d->sample_rate /
                         ((double)zr_ltc_rate_specs[d->expected_rate].fps_num /
                          (double)zr_ltc_rate_specs[d->expected_rate].fps_den);
            d->est_frame_samples = 0.8 * d->est_frame_samples + 0.2 * meas;
            d->span_frames++;
            double avg = (double)(d->sample_pos - d->span_start_sample) / (double)d->span_frames;
            /* Faster transmitter -> shorter frame period in receiver samples */
            d->measured_drift_ppm = (nom / avg - 1.0) * 1e6;
        }
    } else {
        d->consecutive_valid = 1;
        d->span_start_sample = d->sample_pos;
        d->span_frames = 0;
    }
    d->last_tc = tc;
    d->have_tc = true;
    d->last_frame_sample = d->sample_pos;

    if (d->consecutive_valid >= d->lock_threshold) {
        if (d->state != ZR_LTC_LOCKED) {
            if (d->lock_events > 0) {
                d->relock_events++;
            }
            d->lock_events++;
            d->state = ZR_LTC_LOCKED;
        }
    } else if (d->state == ZR_LTC_UNLOCKED || d->state == ZR_LTC_LOST) {
        d->state = ZR_LTC_ACQUIRING;
    }
}

/* Feed one mono audio sample in [-1.0, 1.0] into the LTC decoder. */
static inline void zr_ltc_dec_sample(ZrLtcDecoder *d, double sample)
{
    d->sample_pos++;
    /* Hysteresis threshold (~-46 dBFS) to reject silence/noise */
    int8_t sign = d->last_sign;
    if (sample > 0.005) {
        sign = 1;
    } else if (sample < -0.005) {
        sign = -1;
    }

    if (sign != 0 && d->last_sign != 0 && sign != d->last_sign) {
        if (d->have_edge) {
            double dt = (double)(d->sample_pos - d->last_edge_pos);
            double half = 0.5 * d->est_bit_samples;
            double full = d->est_bit_samples;
            double thresh = 0.75 * full;

            if (dt >= 0.25 * full && dt <= 1.5 * full) {
                if (dt < thresh) {
                    /* Half-cell interval: two halves form a '1' bit */
                    if (d->awaiting_second_half) {
                        d->awaiting_second_half = false;
                        d->est_bit_samples = 0.95 * d->est_bit_samples + 0.05 * (2.0 * dt);
                        zr_ltc_dec_push_bit(d, 1);
                    } else {
                        d->awaiting_second_half = true;
                    }
                    (void)half;
                } else {
                    /* Full-cell interval: '0' bit */
                    d->awaiting_second_half = false;
                    d->est_bit_samples = 0.95 * d->est_bit_samples + 0.05 * dt;
                    zr_ltc_dec_push_bit(d, 0);
                }
            } else {
                d->awaiting_second_half = false;
            }
        }
        d->last_edge_pos = d->sample_pos;
        d->have_edge = true;
    }
    if (sign != 0) {
        d->last_sign = sign;
    }

    /* Check sync loss timeout */
    if (d->state == ZR_LTC_LOCKED && d->last_frame_sample > 0) {
        double timeout = (double)d->loss_timeout_frames * d->est_frame_samples;
        if ((double)(d->sample_pos - d->last_frame_sample) > timeout) {
            d->state = ZR_LTC_LOST;
            d->consecutive_valid = 0;
            d->loss_events++;
        }
    }
}

/* ---- QOM config parser & JSON telemetry --------------------------------- */

static inline bool zr_ltc_parse_rate(const char *s, ZrLtcRate *out)
{
    if (!s || !out) {
        return false;
    }
    for (unsigned i = 0; i < ZR_LTC_RATE_COUNT; i++) {
        if (!strcmp(s, zr_ltc_rate_specs[i].name)) {
            *out = (ZrLtcRate)i;
            return true;
        }
    }
    if (!strcmp(s, "29.97ndf")) {
        *out = ZR_LTC_29_97_NDF;
        return true;
    }
    return false;
}

/* Parse QOM string:
 *   "off" | "fps=23.976|24|25|29.97|29.97df|29.97ndf|30[,tc=HH:MM:SS:FF][,drift_ppm=X][,level_db=X][,channel=left|right|both][,mute=0|1]"
 */
static inline bool zr_ltc_gen_parse_config(ZrLtcGenerator *g, const char *cfg)
{
    if (!g || !cfg || !*cfg) {
        return false;
    }
    if (!strcmp(cfg, "off")) {
        zr_ltc_gen_init(g);
        return true;
    }
    ZrLtcGenerator tmp = *g;
    if (!tmp.sample_rate) {
        zr_ltc_gen_init(&tmp);
    }
    tmp.enabled = true;
    char buf[256];
    if (strlen(cfg) >= sizeof(buf)) {
        return false;
    }
    snprintf(buf, sizeof(buf), "%s", cfg);
    bool tc_set = false;
    char *p = buf;
    while (p && *p) {
        char *sep = p;
        while (*sep && *sep != ',' && *sep != ';') {
            sep++;
        }
        if (*sep) {
            *sep++ = '\0';
        } else {
            sep = NULL;
        }
        char *eq = strchr(p, '=');
        if (!eq) {
            return false;
        }
        *eq++ = '\0';
        if (!strcmp(p, "fps")) {
            if (!zr_ltc_parse_rate(eq, &tmp.rate)) {
                return false;
            }
            tmp.tc.drop_frame = zr_ltc_rate_specs[tmp.rate].drop_frame;
            if (tmp.tc.frames >= zr_ltc_rate_specs[tmp.rate].nominal_fps) {
                tmp.tc.frames = 0;
            }
            tc_set = true;
        } else if (!strcmp(p, "tc")) {
            unsigned h, m, s, f;
            if (sscanf(eq, "%u%*[:/;.]%u%*[:/;.]%u%*[:/;.]%u", &h, &m, &s, &f) != 4 ||
                h >= 24 || m >= 60 || s >= 60 || f >= 30) {
                return false;
            }
            tmp.tc.hours = (uint8_t)h;
            tmp.tc.minutes = (uint8_t)m;
            tmp.tc.seconds = (uint8_t)s;
            tmp.tc.frames = (uint8_t)f;
            tc_set = true;
        } else if (!strcmp(p, "drift_ppm")) {
            double v = strtod(eq, NULL);
            if (v < -2000.0 || v > 2000.0) {
                return false;
            }
            tmp.drift_ppm = v;
        } else if (!strcmp(p, "level_db")) {
            double v = strtod(eq, NULL);
            if (v < -60.0 || v > 0.0) {
                return false;
            }
            tmp.level_db = v;
        } else if (!strcmp(p, "channel")) {
            if (!strcmp(eq, "left")) {
                tmp.channel = ZR_LTC_CH_LEFT;
            } else if (!strcmp(eq, "right")) {
                tmp.channel = ZR_LTC_CH_RIGHT;
            } else if (!strcmp(eq, "both")) {
                tmp.channel = ZR_LTC_CH_BOTH;
            } else {
                return false;
            }
        } else if (!strcmp(p, "mute")) {
            if (!strcmp(eq, "1") || !strcmp(eq, "true") || !strcmp(eq, "on")) {
                tmp.muted = true;
            } else if (!strcmp(eq, "0") || !strcmp(eq, "false") || !strcmp(eq, "off")) {
                tmp.muted = false;
            } else {
                return false;
            }
        } else {
            return false;
        }
        p = sep;
    }
    if (!zr_ltc_tc_valid(&tmp.tc, tmp.rate)) {
        return false;
    }
    if (tc_set) {
        tmp.bit_index = 0;
        tmp.bit_phase = 0.0;
        tmp.mid_flipped = false;
        zr_ltc_encode_frame(&tmp.tc, tmp.rate, tmp.bits);
    }
    *g = tmp;
    return true;
}

static inline int zr_ltc_gen_format_state(const ZrLtcGenerator *g,
                                          char *buf, size_t cap)
{
    const char *ch = g->channel == ZR_LTC_CH_RIGHT ? "right" :
                     g->channel == ZR_LTC_CH_BOTH ? "both" : "left";
    const ZrLtcRateSpec *sp = &zr_ltc_rate_specs[g->rate < ZR_LTC_RATE_COUNT ? g->rate : ZR_LTC_25];
    char sep = sp->drop_frame ? ';' : ':';
    return snprintf(buf, cap,
        "{\"enabled\":%s,\"model_tier\":\"experimental-synthetic-audio\","
        "\"fps\":\"%s\",\"tc\":\"%02u:%02u:%02u%c%02u\","
        "\"drop_frame\":%s,\"drift_ppm\":%.2f,\"level_db\":%.1f,"
        "\"channel\":\"%s\",\"muted\":%s,\"frames_generated\":%llu}",
        g->enabled ? "true" : "false",
        sp->name,
        g->tc.hours, g->tc.minutes, g->tc.seconds, sep, g->tc.frames,
        sp->drop_frame ? "true" : "false",
        g->drift_ppm, g->level_db, ch,
        g->muted ? "true" : "false",
        (unsigned long long)g->frames_generated);
}

#endif /* NIKON_ZR_LTC_H */
