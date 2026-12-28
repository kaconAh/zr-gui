/* SPDX-License-Identifier: GPL-2.0-or-later
 * Rate control for the functional Wave5 encoders.
 *
 * The firmware programs a bit rate, a VBV buffer in milliseconds and QP limits
 * (SEQ_PARAM, registers 154, 158, 15c and 168). x264 and x265 get one QP per
 * picture from this file; their own rate control cannot be used, because the
 * start of a reordered period codes the same picture in several encoders.
 *
 * The size of a picture is predicted before it is coded, from the activity of
 * its source and the quantizer step, so a cut to noise raises the QP of that
 * picture and not only of the next one. The prediction is corrected per picture
 * type by the sizes that came out.
 *
 * What is known from files of the camera (H.264 proxies, 24 to 120p): the first
 * picture has QP 21 to 23, the QP then falls quickly in the first period and
 * slowly later, down to a floor just above the lowest allowed QP; I and P
 * pictures are close together and B pictures about 1.5 higher. Easy scenes stay
 * below the requested rate at that floor. The algorithm of the chip itself is
 * not known: its QP also changes inside a picture, here it does not.
 */
#ifndef NIKON_WAVE5_RATE_H
#define NIKON_WAVE5_RATE_H
#include <math.h>

typedef struct WlRateRequest {
    bool on;
    uint32_t bits_per_second;
    unsigned vbv_ms;
    unsigned min_qp[3], max_qp[3];  /* I, P, B */
    unsigned first_qp[3];           /* first pictures of a take */
} WlRateRequest;

/* Public Wave5 SEQ_PARAM layout. 154: bits per second. 158: bit 0 rate control on,
 * bits 14..19 first QP (63: automatic), bits 20.. VBV buffer in ms. 15c: I pictures,
 * 168: P and B pictures, each min | max << 6. gop: QPs of the first pictures I, P, B. */
static WlRateRequest wl_rate_parse(uint32_t r154, uint32_t r158, uint32_t r15c, uint32_t r168, const unsigned gop[3])
{
    WlRateRequest want = {.on = r158 & 1 && r154, .bits_per_second = r154, .vbv_ms = r158 >> 20};
    unsigned limits[3] = {r15c & 0xfff, r168 & 0xfff, (r168 >> 12) & 0xfff}, first = (r158 >> 14) & 63;
    for (unsigned n = 0; n < 3; n++) {
        want.min_qp[n] = MIN(limits[n] & 63, 51);
        want.max_qp[n] = limits[n] >> 6 ? MIN(limits[n] >> 6, 51) : 51;
        want.max_qp[n] = MAX(want.max_qp[n], want.min_qp[n]);
        want.first_qp[n] = first <= 51 ? MIN(51, first + gop[n] - gop[0]) : gop[n];
    }
    return want;
}

typedef struct WlRateActivity { double intra, inter; } WlRateActivity;

typedef struct WlRate {
    WlRateRequest want;
    unsigned width, height, bpp, scale, step;
    unsigned count[3];              /* pictures of a period: I, P, B */
    double budget, debt;            /* bits per picture; bits spent too much (or saved, < 0) */
    double activity[3], factor[3], learned_at[3];
    uint8_t *reference;             /* sampled rows of the last reference source */
    bool have_reference, started;
    int base;                       /* QP of P pictures */
    unsigned groups;                /* in this period */
} WlRate;

static void wl_rate_free(WlRate *r)
{
    if (r) { g_free(r->reference); g_free(r); }
}

/* period: pictures from one I to the next, group: pictures from one P to the next. */
static WlRate *wl_rate_new(const WlRateRequest *want, unsigned width, unsigned height, unsigned depth,
                           unsigned fps_n, unsigned fps_d, unsigned period, unsigned group, double factor)
{
    if (!want || !want->on || !want->bits_per_second || !fps_n || !fps_d) { return NULL; }
    WlRate *r = g_new0(WlRate, 1);
    r->want = *want; r->width = width; r->height = height; r->bpp = depth > 8 ? 2 : 1;
    r->scale = depth > 8 ? 1U << (depth - 8) : 1;
    r->step = MAX(8, height / 135 / 8 * 8); /* sampled rows: about 135 of every picture */
    period = period ? period : MAX(1, fps_n / fps_d); group = MAX(1, group);
    r->count[0] = 1; r->count[1] = MAX(1, period / group) - 1; r->count[2] = period / group * (group - 1);
    r->budget = (double)want->bits_per_second * fps_d / fps_n;
    for (unsigned n = 0; n < 3; n++) { r->factor[n] = factor; }
    r->base = (int)want->first_qp[1];
    r->reference = g_malloc0((size_t)width * r->bpp * (height / r->step + 1));
    return r;
}

/* Mean difference to the neighbours and, where that is smaller, to the last reference, in 8 bit steps. */
static WlRateActivity wl_rate_activity(WlRate *r, const uint8_t *luma, unsigned stride, bool reference)
{
    uint64_t intra = 0, inter = 0, samples = 0;
    unsigned line = 0;
    for (unsigned y = r->step / 2; y + 1 < r->height; y += r->step, line++) {
        const uint8_t *row = luma + (size_t)y * stride;
        uint8_t *old = r->reference + (size_t)line * r->width * r->bpp;
        for (unsigned x = 0; x + 16 < r->width; x += 16) {
            uint32_t near = 0, before = 0;
            if (r->bpp == 1) {
                const uint8_t *a = row + x, *b = a + stride, *c = old + x;
                for (unsigned k = 0; k < 16; k++) { near += abs(a[k] - a[k + 1]) + abs(a[k] - b[k]); before += abs(a[k] - c[k]); }
            } else {
                const uint16_t *a = (const uint16_t *)row + x, *c = (const uint16_t *)old + x;
                const uint16_t *b = (const uint16_t *)(row + stride) + x;
                for (unsigned k = 0; k < 16; k++) { near += abs(a[k] - a[k + 1]) + abs(a[k] - b[k]); before += abs(a[k] - c[k]); }
            }
            near /= 2; intra += near; inter += MIN(near, before); samples += 16;
        }
        if (reference) { memcpy(old, row, (size_t)r->width * r->bpp); }
    }
    double unit = 1.0 / (MAX(1, samples) * r->scale);
    WlRateActivity a = {intra * unit, (r->have_reference ? inter : intra) * unit};
    r->have_reference |= reference;
    return a;
}

/* Bits per luma sample for activity / quantizer step = 2^-6 .. 2^6. Measured with
 * x264 on noise of four amplitudes at seven QPs; x265 needs about 0.8 of it. */
static double wl_rate_curve(double activity, int qp)
{
    static const double bits[] = {.02, .035, .07, .15, .45, 1.7, 3.5, 5.2, 6.9, 8.7, 11.2, 14, 17};
    double at = log2(MAX(activity, 1e-6) / .625) - qp / 6.0 + 6;
    if (at <= 0) { return bits[0]; }
    if (at >= G_N_ELEMENTS(bits) - 1) { return bits[G_N_ELEMENTS(bits) - 1]; }
    unsigned n = (unsigned)at;
    return bits[n] + (bits[n + 1] - bits[n]) * (at - n);
}

static double wl_rate_bits(const WlRate *r, unsigned type, double activity, int qp)
{
    /* A factor learned from a much simpler picture says nothing about this one. */
    double factor = activity > 2 * r->learned_at[type] ? MAX(r->factor[type], 1) : r->factor[type];
    return factor * wl_rate_curve(activity, qp) * r->width * r->height;
}

/* First pictures give the distance between the types, like CUSTOM_GOP. */
static int wl_rate_type_qp(const WlRate *r, unsigned type, int base)
{
    /* Seen in files: I and P end one above the limit. */
    int low = (int)r->want.min_qp[type] + (r->want.min_qp[type] ? 1 : 0), high = (int)r->want.max_qp[type];
    /* x264 makes QP 0 lossless. */
    return CLAMP(base + (int)r->want.first_qp[type] - (int)r->want.first_qp[1], MAX(1, MIN(low, high)), MAX(1, high));
}

/* Lowest base QP with which a period of pictures like the current ones fits. */
static int wl_rate_needed(const WlRate *r)
{
    unsigned pictures = r->count[0] + r->count[1] + r->count[2];
    double room = MAX(r->budget * pictures - r->debt, r->budget * pictures / 4);
    /* One picture takes at most four shares, or a quarter of a small buffer. */
    double single = r->budget * 4;
    if (r->want.vbv_ms) { single = MAX(r->budget, MIN(single, r->want.bits_per_second / 4000.0 * r->want.vbv_ms)); }
    for (int base = 0; base < 51; base++) {
        double sum = 0, most = 0;
        for (unsigned type = 0; type < 3; type++) {
            if (!r->count[type]) { continue; }
            double bits = wl_rate_bits(r, type, r->activity[type], wl_rate_type_qp(r, type, base));
            sum += bits * r->count[type]; most = MAX(most, bits);
        }
        if (sum <= room && most <= single) { return base; }
    }
    return 51;
}

/* QP of the next picture. type: 0 I, 1 P, 2 B; group: first picture of a group. */
static unsigned wl_rate_qp(WlRate *r, unsigned type, WlRateActivity activity, bool group)
{
    r->activity[type] = type ? activity.inter : activity.intra;
    if (!type || !r->started) { r->activity[0] = activity.intra; }
    if (!r->started) { r->activity[1] = r->activity[2] = 0; }
    int needed = wl_rate_needed(r);
    if (!type) { r->groups = 0; }
    if (r->started && group && needed < r->base) {
        /* Down in steps: five at the first group of a take, three at the start of a period, else one. */
        int step = !type ? 3 : r->groups == 1 && r->base >= (int)r->want.first_qp[1] ? 5 : 1;
        /* Back from a noisy scene. */
        step = MAX(step, (r->base - (int)r->want.first_qp[1] + 1) / 2);
        r->base = MAX(needed, r->base - step);
    }
    if (group) { r->groups++; }
    r->started = true;
    r->base = MAX(r->base, needed);
    int low = (int)r->want.min_qp[1];
    r->base = CLAMP(r->base, low, 51);
    return (unsigned)wl_rate_type_qp(r, type, r->base);
}

static void wl_rate_done(WlRate *r, unsigned type, unsigned qp, WlRateActivity activity, size_t bytes)
{
    double bits = bytes * 8.0, source = type ? activity.inter : activity.intra;
    double expected = wl_rate_curve(source, (int)qp) * r->width * r->height;
    double factor = CLAMP(bits / expected, .01, 10);
    bool other = source > 2 * r->learned_at[type] || source < r->learned_at[type] / 2;
    /* I pictures are too rare for an average. */
    r->factor[type] = other || !type ? factor : (r->factor[type] + factor) / 2;
    r->learned_at[type] = source;
    unsigned pictures = r->count[0] + r->count[1] + r->count[2];
    /* What an easy scene left over is lost, except for half a period. */
    r->debt = MAX(r->debt + bits - r->budget, -r->budget * pictures / 2);
}
#endif
