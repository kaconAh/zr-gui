/* SPDX-License-Identifier: GPL-2.0-or-later
 * AAC-LC encoder step of the ZR audio DSP (channel 1, commands 1, 2 and 3).
 *
 * Contract of the ARM client (C2.00, 402be354..402be930):
 *   cmd1 open {work, input, output, header, 1 or 2 (with ADTS), bits per second,
 *   samples: 1 = 16, 3 = 24, 2 = 32 bit}; cmd2 close; cmd3 codes one block of
 *   1024 stereo samples. Reply word2 is the size of the raw access unit, word3
 *   an error. One block in is one access unit out.
 *
 * Seen in proxy files of the camera and done the same way here: 256 kbit/s
 * constant (683, 682, 683 bytes ..), one channel pair with a common window, KBD
 * long windows, 41 scale factor bands (16.5 kHz).
 *
 * Delay: the ARM leaves the first access unit out of the file (every packet of an
 * emulated take is unit n + 1 of this encoder, bit for bit), and in a take of a
 * camera the proxy sound is 1079 samples behind the R3D sound, from start to end.
 * So the DSP is 1024 + 1079 samples late: the overlap of the transform and
 * ZR_AAC_AHEAD samples of look-ahead. One take is the evidence for this number.
 *
 * Not the same: the camera changes to short windows at a hard attack and may have
 * a better noise allocation. No QEMU dependency, so that the host test can use it. */
#ifndef NIKON_ZR_AAC_ENCODE_H
#define NIKON_ZR_AAC_ENCODE_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "nikon-zr-aac-tables.h"

#define ZR_AAC_BLOCK 1024U
#define ZR_AAC_BANDS 41U
#define ZR_AAC_AHEAD 1079U
#define ZR_AAC_MAX_OUTPUT 0x1000U          /* the ARM clears this much */
#define ZR_AAC_PI 3.14159265358979323846
#define ZR_AAC_FINEST 110                  /* step about 10 dB below the noise of 16 bit */

typedef struct ZrAacEncoder {
    bool open;
    uint32_t bits_per_second, width;       /* width: bytes per sample */
    uint64_t blocks;
    float last[2][ZR_AAC_BLOCK], ahead[2][ZR_AAC_AHEAD];
} ZrAacEncoder;

static const uint16_t zr_aac_bands[ZR_AAC_BANDS + 1] = {
    0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 48, 56, 64, 72, 80, 88, 96, 108, 120, 132,
    144, 160, 176, 196, 216, 240, 264, 292, 320, 352, 384, 416, 448, 480, 512, 544, 576,
    608, 640, 672, 704,
};

typedef struct ZrAacBits { uint8_t *data; uint32_t at, limit; } ZrAacBits;

static void zr_aac_put(ZrAacBits *b, unsigned count, uint32_t value)
{
    while (count--) {
        if (b->at < b->limit && (value >> count & 1)) { b->data[b->at >> 3] |= 0x80 >> (b->at & 7); }
        b->at++;
    }
}

static void zr_aac_code(ZrAacBits *b, uint32_t entry) { zr_aac_put(b, entry >> 24, entry & 0xffffff); }

static bool zr_aac_encoder_open(ZrAacEncoder *e, uint32_t bits_per_second, uint32_t format)
{
    memset(e, 0, sizeof(*e));
    e->width = format == 1 ? 2 : format == 3 ? 3 : format == 2 ? 4 : 0;
    e->bits_per_second = bits_per_second;
    /* An access unit has at most 6144 bits for each channel. */
    e->open = e->width && bits_per_second >= 32000 && bits_per_second <= 576000;
    return e->open;
}

/* Kaiser-Bessel (alpha 4) half window. */
static const float *zr_aac_window(void)
{
    static float window[ZR_AAC_BLOCK];
    if (!window[ZR_AAC_BLOCK - 1]) {
        double sum[ZR_AAC_BLOCK + 1], total = 0;
        for (unsigned n = 0; n <= ZR_AAC_BLOCK; n++) {
            double x = 2.0 * n / ZR_AAC_BLOCK - 1, z = ZR_AAC_PI * 4 * sqrt(1 - x * x) / 2, term = 1, bessel = 1;
            for (unsigned k = 1; k < 60; k++) { term *= z / k; bessel += term * term; }
            total += bessel; sum[n] = total;
        }
        for (unsigned n = 0; n < ZR_AAC_BLOCK; n++) { window[n] = (float)sqrt(sum[n] / total); }
    }
    return window;
}

/* 1024 lines of 2048 windowed samples: a complex FFT of 512 points. */
static void zr_aac_mdct(const float *in, float *out)
{
    enum { N = 2048, M = 512 };
    static float turn[M][2], root[M / 2][2];
    static uint16_t order[M];
    if (!order[1]) {
        for (unsigned n = 0; n < M; n++) {
            double a = -2 * ZR_AAC_PI * (n + .125) / N;
            turn[n][0] = (float)cos(a); turn[n][1] = (float)sin(a);
            for (unsigned k = 0; k < 9; k++) { order[n] |= (n >> k & 1) << (8 - k); }
        }
        for (unsigned n = 0; n < M / 2; n++) {
            root[n][0] = (float)cos(2 * ZR_AAC_PI * n / M); root[n][1] = (float)-sin(2 * ZR_AAC_PI * n / M);
        }
    }
    float folded[N / 2], z[M][2];
    for (unsigned n = 0; n < N / 4; n++) {
        folded[n] = -in[3 * N / 4 - 1 - n] - in[3 * N / 4 + n];
        folded[N / 4 + n] = in[n] - in[N / 2 - 1 - n];
    }
    for (unsigned n = 0; n < M; n++) {
        float re = folded[2 * n], im = folded[N / 2 - 1 - 2 * n];
        z[order[n]][0] = re * turn[n][0] - im * turn[n][1];
        z[order[n]][1] = re * turn[n][1] + im * turn[n][0];
    }
    for (unsigned half = 1; half < M; half *= 2) {
        for (unsigned first = 0; first < M; first += 2 * half) {
            for (unsigned n = 0; n < half; n++) {
                const float *w = root[n * (M / 2 / half)];
                float *a = z[first + n], *b = z[first + n + half];
                float re = b[0] * w[0] - b[1] * w[1], im = b[0] * w[1] + b[1] * w[0];
                b[0] = a[0] - re; b[1] = a[1] - im; a[0] += re; a[1] += im;
            }
        }
    }
    for (unsigned n = 0; n < M; n++) {
        float re = z[n][0] * turn[n][0] - z[n][1] * turn[n][1];
        float im = z[n][0] * turn[n][1] + z[n][1] * turn[n][0];
        out[2 * n] = re; out[N / 2 - 1 - 2 * n] = -im;
    }
}

typedef struct ZrAacChannel {
    float lines[ZR_AAC_BLOCK], power[ZR_AAC_BLOCK];     /* power: |line| ^ 3/4 */
    float step[ZR_AAC_BANDS];                           /* wanted step in quarter octaves */
    float peak[ZR_AAC_BANDS];
    int scale[ZR_AAC_BANDS];
    int16_t q[ZR_AAC_BLOCK];
    uint8_t book[ZR_AAC_BANDS];
} ZrAacChannel;

static uint32_t zr_aac_escape_bits(int value)
{
    unsigned top = 4;
    while (value >> (top + 1)) { top++; }
    return 2 * top - 3;                                 /* top - 4 ones, a zero, top bits */
}

/* Codes one band with a book, or only counts (b NULL). */
static uint32_t zr_aac_band(ZrAacBits *b, unsigned book, const int16_t *q, unsigned count)
{
    static const uint8_t base[12] = {0, 3, 3, 3, 3, 9, 9, 8, 8, 13, 13, 17};
    const uint32_t *codes = zr_aac_codes[book];
    unsigned dim = book < 5 ? 4 : 2, low = book < 3 ? 1 : book == 5 || book == 6 ? 4 : 0;
    uint32_t bits = 0;
    for (unsigned n = 0; n < count; n += dim) {
        unsigned index = 0;
        for (unsigned k = 0; k < dim; k++) {
            int v = q[n + k];
            unsigned digit = low ? (unsigned)(v + (int)low) : (unsigned)(v < 0 ? -v : v);
            index = index * base[book] + (book == 11 && digit > 16 ? 16 : digit);
        }
        bits += codes[index] >> 24;
        if (b) { zr_aac_code(b, codes[index]); }
        for (unsigned k = 0; k < dim && !low; k++) {
            if (q[n + k]) { bits++; if (b) { zr_aac_put(b, 1, q[n + k] < 0); } }
        }
        for (unsigned k = 0; k < dim && book == 11; k++) {
            int v = q[n + k] < 0 ? -q[n + k] : q[n + k];
            if (v < 16) { continue; }
            uint32_t length = zr_aac_escape_bits(v), top = (length + 3) / 2;
            bits += length;
            if (b) {
                zr_aac_put(b, top - 4, 0xffffffff); zr_aac_put(b, 1, 0);
                zr_aac_put(b, top, (uint32_t)v & ((1U << top) - 1));
            }
        }
    }
    return bits;
}

/* Quantizes a channel and chooses the books. Returns the bits of its stream, UINT32_MAX = too large values. */
static uint32_t zr_aac_quantize(ZrAacChannel *c, int offset)
{
    static const uint16_t most[12] = {0, 1, 1, 2, 2, 4, 4, 7, 7, 12, 12, 8191};
    uint32_t cost[12], total = 0;
    uint8_t from[ZR_AAC_BANDS][12];
    int before = -1;
    for (unsigned n = 0; n < ZR_AAC_BANDS; n++) {
        unsigned first = zr_aac_bands[n], count = zr_aac_bands[n + 1] - first;
        int scale = (int)lrintf(c->step[n]) + offset, largest = 0;
        scale = scale < ZR_AAC_FINEST ? ZR_AAC_FINEST : scale > 250 ? 250 : scale;
        if (before >= 0) { scale = scale > before + 60 ? before + 60 : scale < before - 60 ? before - 60 : scale; }
        /* A step of scale 100 is 2^-16 of full scale. */
        float factor = exp2f(-.75f * ((scale - 100) * .25f - 16));
        if (c->peak[n] * factor + .4054f >= 8191) { return UINT32_MAX; }
        for (unsigned k = first; k < first + count; k++) {
            int v = (int)(c->power[k] * factor + .4054f);
            largest = v > largest ? v : largest;
            c->q[k] = (int16_t)(c->lines[k] < 0 ? -v : v);
        }
        /* An empty band inside a section repeats the scale before it (one bit). */
        bool spare = !largest && before >= 0;
        c->scale[n] = spare ? before : scale;
        if (largest) {
            total += zr_aac_scale_codes[before < 0 ? 60 : scale - before + 60] >> 24;
            before = scale;
        }
        /* The cheapest book for each band, with 9 bits for each change. */
        uint32_t next[12], best = 0;
        for (unsigned book = 1; book < 12 && n; book++) { best = cost[book] < cost[best] ? book : best; }
        for (unsigned book = 0; book < 12; book++) {
            uint32_t bits = book && largest <= most[book] && (largest || spare) ?
                            zr_aac_band(NULL, book, c->q + first, count) + spare :
                            !book && !largest ? 0 : 1000000;
            uint32_t stay = n ? cost[book] : 1000000, change = (n ? cost[best] : 0) + 9;
            from[n][book] = stay <= change ? (uint8_t)book : (uint8_t)best;
            next[book] = bits + (stay <= change ? stay : change);
        }
        memcpy(cost, next, sizeof(cost));
    }
    unsigned best = 0;
    for (unsigned book = 1; book < 12; book++) { best = cost[book] < cost[best] ? book : best; }
    /* Gain, three flags; a section of 31 bands and more has a longer length. */
    total += cost[best] + 8 + 3 + 5;
    for (unsigned n = ZR_AAC_BANDS; n--; best = from[n][best]) { c->book[n] = (uint8_t)best; }
    return total;
}

static void zr_aac_write_channel(ZrAacBits *b, const ZrAacChannel *c)
{
    int before = 100;
    for (unsigned n = ZR_AAC_BANDS; n--; ) { before = c->book[n] ? c->scale[n] : before; }
    zr_aac_put(b, 8, (uint32_t)before);
    for (unsigned n = 0, end; n < ZR_AAC_BANDS; n = end) {
        for (end = n + 1; end < ZR_AAC_BANDS && c->book[end] == c->book[n]; end++) { }
        unsigned length = end - n;
        zr_aac_put(b, 4, c->book[n]);
        for (; length >= 31; length -= 31) { zr_aac_put(b, 5, 31); }
        zr_aac_put(b, 5, length);
    }
    for (unsigned n = 0; n < ZR_AAC_BANDS; n++) {
        if (c->book[n]) { zr_aac_code(b, zr_aac_scale_codes[c->scale[n] - before + 60]); before = c->scale[n]; }
    }
    zr_aac_put(b, 3, 0);                                /* no pulse, TNS or gain control */
    for (unsigned n = 0; n < ZR_AAC_BANDS; n++) {
        if (c->book[n]) { zr_aac_band(b, c->book[n], c->q + zr_aac_bands[n], zr_aac_bands[n + 1] - zr_aac_bands[n]); }
    }
}

/* One block of interleaved little-endian PCM to one raw access unit. Returns its size, 0 = not open. */
static uint32_t zr_aac_encode(ZrAacEncoder *e, const uint8_t *pcm, uint8_t out[ZR_AAC_MAX_OUTPUT])
{
    if (!e->open) { return 0; }
    const float *window = zr_aac_window();
    ZrAacChannel channel[2];
    float energy[4][ZR_AAC_BANDS];                      /* left, right, middle, side; per line */
    uint64_t middle_side = 0;
    for (unsigned side = 0; side < 2; side++) {
        float block[ZR_AAC_AHEAD + ZR_AAC_BLOCK], windowed[2 * ZR_AAC_BLOCK];
        memcpy(block, e->ahead[side], sizeof(e->ahead[side]));
        for (unsigned n = 0; n < ZR_AAC_BLOCK; n++) {
            const uint8_t *p = pcm + (2 * n + side) * e->width;
            uint32_t v = 0;
            for (unsigned k = 0; k < e->width; k++) { v |= (uint32_t)p[k] << (8 * (4 - e->width + k)); }
            block[ZR_AAC_AHEAD + n] = (float)(int32_t)v / 2147483648.0f;
        }
        memcpy(e->ahead[side], block + ZR_AAC_BLOCK, sizeof(e->ahead[side]));
        for (unsigned n = 0; n < ZR_AAC_BLOCK; n++) {
            windowed[n] = e->last[side][n] * window[n];
            windowed[ZR_AAC_BLOCK + n] = block[n] * window[ZR_AAC_BLOCK - 1 - n];
        }
        memcpy(e->last[side], block, sizeof(e->last[side]));
        zr_aac_mdct(windowed, channel[side].lines);
    }
    for (unsigned n = 0; n < ZR_AAC_BANDS; n++) {
        float sum[4] = {0};
        unsigned count = zr_aac_bands[n + 1] - zr_aac_bands[n];
        for (unsigned k = zr_aac_bands[n]; k < zr_aac_bands[n + 1]; k++) {
            float l = channel[0].lines[k], r = channel[1].lines[k], m = (l + r) / 2, s = (l - r) / 2;
            sum[0] += l * l; sum[1] += r * r; sum[2] += m * m; sum[3] += s * s;
        }
        for (unsigned k = 0; k < 4; k++) { energy[k][n] = sum[k] / count; }
        if (4 * sum[2] * sum[3] < sum[0] * sum[1]) {
            middle_side |= 1ULL << n;
            for (unsigned k = zr_aac_bands[n]; k < zr_aac_bands[n + 1]; k++) {
                float l = channel[0].lines[k], r = channel[1].lines[k];
                channel[0].lines[k] = (l + r) / 2; channel[1].lines[k] = (l - r) / 2;
            }
        }
    }
    /* Allowed noise: below the energy that masks it, which spreads 30 dB a Bark down and 12 dB up
     * (a band is about half a Bark). The rate decides how far below. */
    for (unsigned side = 0; side < 2; side++) {
        ZrAacChannel *c = &channel[side];
        float mask[ZR_AAC_BANDS], other[ZR_AAC_BANDS];
        for (unsigned pass = 0; pass < 2; pass++) {
            float *m = pass ? other : mask;
            memcpy(m, energy[side ^ pass], sizeof(mask));
            for (unsigned n = 1; n < ZR_AAC_BANDS; n++) { m[n] = fmaxf(m[n], m[n - 1] * .25f); }
            for (unsigned n = ZR_AAC_BANDS - 1; n--; ) { m[n] = fmaxf(m[n], m[n + 1] * .03f); }
        }
        for (unsigned n = 0; n < ZR_AAC_BANDS; n++) {
            bool both = middle_side >> n & 1;
            float allowed = (both ? fminf(mask[n], other[n]) / 2 : mask[n]) + 1e-14f;
            /* Half of the way between equal noise and noise that follows the mask. */
            c->step[n] = 100 + 64 + 2 * log2f(allowed) * .5f;
            c->peak[n] = 0;
            for (unsigned k = zr_aac_bands[n]; k < zr_aac_bands[n + 1]; k++) {
                float a = fabsf(c->lines[k]);
                c->power[k] = sqrtf(a * sqrtf(a));
                c->peak[n] = fmaxf(c->peak[n], c->power[k]);
            }
        }
    }
    /* Constant rate: 683, 682, 683 bytes at 256 kbit/s. */
    uint64_t rate = (uint64_t)e->bits_per_second * ZR_AAC_BLOCK, unit = 8 * 48000;
    uint32_t bytes = (uint32_t)(((e->blocks + 1) * rate * 2 + unit) / (2 * unit) - (e->blocks * rate * 2 + unit) / (2 * unit));
    e->blocks++;
    unsigned mask_bits = middle_side ? middle_side == (1ULL << ZR_AAC_BANDS) - 1 ? 0 : ZR_AAC_BANDS : 0;
    /* Element and window header, M/S flags, end. */
    unsigned overhead = 3 + 4 + 1 + 11 + 2 + mask_bits + 3;
    if (bytes > ZR_AAC_MAX_OUTPUT || bytes * 8 < overhead) { return 0; }
    uint32_t room = bytes * 8 - overhead;
    int low = -200, high = 200;                         /* high always fits */
    while (low < high) {
        int middle = low + (high - low) / 2;
        uint32_t a = zr_aac_quantize(&channel[0], middle), b = a > room ? UINT32_MAX : zr_aac_quantize(&channel[1], middle);
        if (b != UINT32_MAX && a + b <= room) { high = middle; } else { low = middle + 1; }
    }
    zr_aac_quantize(&channel[0], high); zr_aac_quantize(&channel[1], high);
    memset(out, 0, ZR_AAC_MAX_OUTPUT);
    ZrAacBits bits = {out, 0, bytes * 8};
    zr_aac_put(&bits, 3, 1); zr_aac_put(&bits, 4, 0); zr_aac_put(&bits, 1, 1);
    zr_aac_put(&bits, 1, 0); zr_aac_put(&bits, 2, 0); zr_aac_put(&bits, 1, 1);
    zr_aac_put(&bits, 6, ZR_AAC_BANDS); zr_aac_put(&bits, 1, 0);
    zr_aac_put(&bits, 2, mask_bits ? 1 : middle_side ? 2 : 0);
    for (unsigned n = 0; n < mask_bits; n++) { zr_aac_put(&bits, 1, middle_side >> n & 1); }
    zr_aac_write_channel(&bits, &channel[0]); zr_aac_write_channel(&bits, &channel[1]);
    /* Reserve the three-bit end marker before unsigned subtraction. */
    if (bits.at > bits.limit - 3) { return 0; }
    /* Fill elements up to the size, then the end. */
    for (uint32_t left; (left = bytes * 8 - 3 - bits.at) >= 7; ) {
        uint32_t fill = (left - 7) / 8;
        zr_aac_put(&bits, 3, 6);
        if (fill > 15) {
            fill = (left - 15) / 8 < 269 ? (left - 15) / 8 : 269;
            zr_aac_put(&bits, 4, 15); zr_aac_put(&bits, 8, fill - 14);
        } else {
            fill = fill < 14 ? fill : 14;
            zr_aac_put(&bits, 4, fill);
        }
        bits.at += fill * 8;
    }
    zr_aac_put(&bits, 3, 7);
    return bytes;
}

/* ADTS header of a raw access unit: MPEG-4 LC, 48 kHz, stereo, no CRC. */
static void zr_aac_adts(uint32_t bytes, uint8_t header[7])
{
    bytes += 7;
    header[0] = 0xff; header[1] = 0xf1; header[2] = 0x4c; header[3] = (uint8_t)(0x80 | bytes >> 11);
    header[4] = (uint8_t)(bytes >> 3); header[5] = (uint8_t)(bytes << 5 | 0x1f); header[6] = 0xfc;
}
#endif
