/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Optional exposure index gain of the live view picture LV1 (ZR_LV_EI_GAIN=1, default off).
 *
 * In R3D NE the RAW samples depend on the base ISO only. The exposure index is a
 * development gain, so it may show in the live view and never in the RAW data. Stock
 * C2.00 (MAIN 3816aedf...) defines everything used here:
 *   a03f0a798  pointer to the plan the live view runs with; 4116c5e0 starts it from there
 *   41385290   alias above c40000000 -> physical address: minus 400000000
 *   41094a58   compares two plans. For movie (+0 = 1), format 7 (+39c), tone 3 (+3d8) the
 *              value is EI - (base ? 108 : c0), EI = +1b84 / +1b80, base = +1b98
 *   40e78cb8   rescales {denominator, value}: value * new / old, C division
 *   4129fc24   steps are 1/24 EV with 78 = ISO 100; limits 90..f0 (EI 200..3200, base 800)
 *              and d8..138 (EI 1600..25600, base 6400), so 0 is EI = base ISO
 * The active plan is read, not the setting (a04097718): a firmware that holds back the
 * restart keeps the old brightness, as on the body.
 *
 * Not modelled: where the ISP applies the gain, the frame on which it changes, ISO in
 * N-RAW, H.265 or photo, and the other outputs (LV0, LV2, main/proxy). Anything that is
 * not a complete plausible R3D plan gives gain 1. */
#ifndef NIKON_ZR_EV_GAIN_H
#define NIKON_ZR_EV_GAIN_H

#include <math.h>

#define ZR_EV_GAIN_ONE          65536u
#define ZR_EV_PLAN_POINTER      UINT64_C(0xa03f0a798)
#define ZR_EV_ALIAS             UINT64_C(0xc40000000)
#define ZR_EV_ALIAS_OFFSET      UINT64_C(0x400000000)
#define ZR_EV_STEPS             24
#define ZR_EV_LIMIT             (2 * ZR_EV_STEPS)       /* both ranges of 4129fc24 are base +- 2 EV */

typedef struct ZrEvPlan {
    uint32_t mode, format, tone, denominator, index, base;      /* +0 +39c +3d8 +1b80 +1b84 +1b98 */
} ZrEvPlan;

typedef struct ZrEvGain {
    uint32_t gain;              /* 16.16 of the last LV1 picture, 0 before the first */
    uint32_t cache_gain;        /* part of the key of raw_pipeline_cache[1] */
} ZrEvGain;

static inline uint64_t zr_ev_plan_physical(uint64_t pointer)
{
    return pointer > ZR_EV_ALIAS ? pointer - ZR_EV_ALIAS_OFFSET : pointer;
}

static inline uint32_t zr_ev_plan_gain(const ZrEvPlan *p)
{
    if (p->mode != 1 || p->format != 7 || p->tone != 3 || p->base > 1 ||
        !p->denominator || p->denominator > 0x400 || p->index > 0x4000) {
        return ZR_EV_GAIN_ONE;
    }
    int index = (int)(p->index * ZR_EV_STEPS / p->denominator);
    int steps = index - (p->base ? 0x108 : 0xc0);
    steps = CLAMP(steps, -ZR_EV_LIMIT, ZR_EV_LIMIT);        /* 4129fc24 limits it the same way */
    return (uint32_t)lrint(ZR_EV_GAIN_ONE * exp2((double)steps / ZR_EV_STEPS));
}

/* A view of `from` with linear gain in front of the tone curve. The samples stay shared
 * and untouched. One caller (the pipeline tick); the table serves until the next call. */
static NikonRawPixels zr_ev_gain_view(const NikonRawPixels *from, uint32_t gain)
{
    static uint8_t tone[65536];
    static uint32_t of_gain;
    static unsigned of_black, of_white;
    NikonRawPixels view = *from;
    if (gain == ZR_EV_GAIN_ONE) { return view; }            /* the ordinary table, bit exact */
    if (of_gain != gain || of_black != from->black || of_white != from->white) {
        for (unsigned i = 0; i < 65536; i++) {
            double v = CLAMP(((double)i - from->black) * gain / ZR_EV_GAIN_ONE /
                             (from->white - from->black), 0, 1);
            tone[i] = lrint(nikon_raw_tone_curve(v) * 255);
        }
        of_gain = gain; of_black = from->black; of_white = from->white;
    }
    view.tone = tone;
    return view;
}
#endif

#if defined(ZR_EV_GAIN_IMPL) && !defined(ZR_EV_GAIN_IMPL_DONE)
#define ZR_EV_GAIN_IMPL_DONE
static bool zr_ev_gain_word(uint64_t address, uint32_t *value)
{
    uint8_t b[4];
    if (address_space_read(&address_space_memory, address, MEMTXATTRS_UNSPECIFIED, b, 4) != MEMTX_OK) {
        return false;
    }
    *value = ldl_le_p(b);
    return true;
}

static bool zr_ev_gain_plan(ZrEvPlan *p)
{
    uint8_t b[8];
    if (address_space_read(&address_space_memory, ZR_EV_PLAN_POINTER, MEMTXATTRS_UNSPECIFIED, b, 8) != MEMTX_OK) {
        return false;
    }
    uint64_t at = zr_ev_plan_physical(ldq_le_p(b));
    /* Main RAM only: a stray pointer must not read a device register. */
    if ((at & 3) || at < UINT64_C(0xa00000000) || at >= UINT64_C(0xb00000000)) { return false; }
    return zr_ev_gain_word(at, &p->mode) && zr_ev_gain_word(at + 0x39c, &p->format) &&
        zr_ev_gain_word(at + 0x3d8, &p->tone) && zr_ev_gain_word(at + 0x1b80, &p->denominator) &&
        zr_ev_gain_word(at + 0x1b84, &p->index) && zr_ev_gain_word(at + 0x1b98, &p->base);
}

/* Gain of the LV1 picture made now. The trace gets `lv_ei` on every change: w/h = EI and
 * its denominator, pitch = base, source = gain 16.16. */
static uint32_t zr_ev_gain_now(NikonZ9State *s)
{
    static int enabled = -1;
    if (enabled < 0) { enabled = !g_strcmp0(g_getenv("ZR_LV_EI_GAIN"), "1"); }
    if (!enabled) { return ZR_EV_GAIN_ONE; }
    ZrEvPlan p = {0};
    uint32_t gain = zr_ev_gain_plan(&p) ? zr_ev_plan_gain(&p) : ZR_EV_GAIN_ONE;
    if (gain != s->zr_ev_gain.gain) {
        s->zr_ev_gain.gain = gain;
        zr_frame_event(s, "lv_ei", 0, 0, p.index, p.denominator, p.base, 0, 1, gain, 0);
    }
    return gain;
}
#endif
