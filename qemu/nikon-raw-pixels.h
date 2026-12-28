/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional RGGB cell demosaic and resampling, shared by lab ISP models.
 * Based on the project's Z7 pixel path, with explicit input dimensions/range.
 * No guest-memory, camera-specific register, interrupt or display access. */
#include "nikon-host-rows.h"
#include <math.h>

/* Bounded 16-bit containers cover both Z9 and ZR full still frames.
 * These bounds describe host input storage, not a sensor wire format. */
#define NIKON_RAW_MAX_DIMENSION 16384U
#define NIKON_RAW_MAX_SAMPLES (UINT64_C(64) * MiB)

typedef struct NikonRawPixels {
    unsigned width, height, white, black;
    uint16_t *samples;
    uint8_t *tone;
    uint16_t *tone10;
} NikonRawPixels;

/* Display curve of a linear value 0..1. */
static inline double nikon_raw_tone_curve(double v)
{ return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }

/* The two tables depend on the range only, and nearly every picture has the range of
 * the one before: 131072 powers take longer than the rest of a small picture. */
static void nikon_raw_tone(NikonRawPixels *p, unsigned black, unsigned white)
{
    static GMutex lock;
    static uint8_t tone[65536];
    static uint16_t tone10[65536];
    static unsigned of_black, of_white;     /* white 0: nothing kept yet */
    g_mutex_lock(&lock);
    if (of_white != white || of_black != black) {
        for (unsigned i = 0; i < 65536; i++) {
            double v = CLAMP(((double)i - black) / (white - black), 0, 1);
            v = nikon_raw_tone_curve(v);
            tone[i] = CLAMP(lrint(v * 255), 0, 255);
            tone10[i] = CLAMP(lrint(v * 1023), 0, 1023);
        }
        of_black = black; of_white = white;
    }
    memcpy(p->tone, tone, sizeof(tone));
    memcpy(p->tone10, tone10, sizeof(tone10));
    g_mutex_unlock(&lock);
}

/* Allocate the final host-order sample buffer. A producer must fill every sample
 * successfully before it publishes this picture to any consumer. */
static NikonRawPixels *nikon_raw_pixels_alloc(unsigned width, unsigned height,
                                              unsigned black, unsigned white)
{
    if (!width || !height || ((width | height) & 1) || width > NIKON_RAW_MAX_DIMENSION ||
        height > NIKON_RAW_MAX_DIMENSION ||
        (uint64_t)width * height > NIKON_RAW_MAX_SAMPLES || black >= white || white > 65535) {
        return NULL;
    }
    NikonRawPixels *p = g_new0(NikonRawPixels, 1);
    p->width = width; p->height = height; p->white = white; p->black = black;
    p->samples = g_new(uint16_t, (size_t)width * height);
    p->tone = g_malloc(65536);
    p->tone10 = g_new(uint16_t, 65536);
    nikon_raw_tone(p, black, white);
    return p;
}

static NikonRawPixels *nikon_raw_pixels_new(const uint8_t *samples,
    unsigned width, unsigned height, unsigned black, unsigned white)
{
    NikonRawPixels *p = nikon_raw_pixels_alloc(width, height, black, white);
    if (!p) { return NULL; }
    for (size_t i = 0; i < (size_t)width * height; i++) {
        p->samples[i] = lduw_le_p(samples + i * 2);
    }
    return p;
}

static void nikon_raw_pixels_rgb(const NikonRawPixels *p, unsigned x, unsigned y,
                                unsigned w, unsigned h, uint8_t rgb[3])
{
    unsigned sx = MIN(p->width / 2 - 1, (uint64_t)x * (p->width / 2) / w) * 2;
    unsigned sy = MIN(p->height / 2 - 1, (uint64_t)y * (p->height / 2) / h) * 2;
    const uint16_t *q = p->samples + (size_t)sy * p->width + sx;
    rgb[0] = p->tone[q[0]];
    rgb[1] = p->tone[((unsigned)q[1] + q[p->width] + 1) / 2];
    rgb[2] = p->tone[q[p->width + 1]];
}

static uint64_t nikon_perf_raw_yuv_us;
static uint64_t nikon_perf_raw_yuv_frames;

/* Compute the largest centered even-phase RGGB Bayer ROI inside a square-pixel
 * scene buffer `p` that matches the target readout aspect ratio (target_w : target_h).
 * Extreme aspect ratios (> 5:2, e.g. line-skipped 6064x1140) fall back to full frame
 * because those readouts are non-square vertically binned/skipped sensor modes. */
static void nikon_raw_aspect_roi(const NikonRawPixels *p,
                                 unsigned target_w, unsigned target_h,
                                 unsigned *roi_x, unsigned *roi_y,
                                 unsigned *roi_w, unsigned *roi_h)
{
    if (!p || !p->width || !p->height || !target_w || !target_h ||
        (uint64_t)target_w * 2 > (uint64_t)target_h * 5 ||
        (uint64_t)target_h * 2 > (uint64_t)target_w * 5) {
        *roi_x = 0; *roi_y = 0;
        *roi_w = p ? p->width : 0;
        *roi_h = p ? p->height : 0;
        return;
    }
    uint64_t lhs = (uint64_t)target_w * p->height;
    uint64_t rhs = (uint64_t)target_h * p->width;
    if (lhs > rhs) {
        /* Target is wider than source (e.g. 16:9 from 3:2): vertical center crop. */
        unsigned rh = (unsigned)((((uint64_t)p->width * target_h + target_w) / (2ULL * target_w)) * 2ULL);
        if (rh < 2) { rh = 2; }
        if (rh > p->height) { rh = p->height; }
        *roi_x = 0;
        *roi_y = ((p->height - rh) / 2) & ~1U;
        *roi_w = p->width;
        *roi_h = rh;
    } else if (lhs < rhs) {
        /* Target is taller than source (e.g. 3:2 from 16:9): horizontal center crop. */
        unsigned rw = (unsigned)((((uint64_t)p->height * target_w + target_h) / (2ULL * target_h)) * 2ULL);
        if (rw < 2) { rw = 2; }
        if (rw > p->width) { rw = p->width; }
        *roi_x = ((p->width - rw) / 2) & ~1U;
        *roi_y = 0;
        *roi_w = rw;
        *roi_h = p->height;
    } else {
        *roi_x = 0; *roi_y = 0;
        *roi_w = p->width; *roi_h = p->height;
    }
}

/* Derive an even-phase Bayer ROI on `p` from IMPRSZ F-block phase/scale/crop/input
 * registers (pass f == NULL if no F-block applies). Normal full-frame LV (crop==0
 * and span >= 98% of src) maps to the full pixel_source; explicit F-block crop or
 * zoom subwindows map proportionally onto `p`.
 * When `p` is a vertically line-skipped/binned sensor readout (aspect > 5:2, e.g.
 * 6064x1140 in H.265) carrying full `scene` aspect, crop `p` proportionally so the
 * output `(w, h)` preserves square-pixel geometry of `scene`. */
static void nikon_raw_f_roi(const uint32_t *f, const NikonRawPixels *p,
                            const NikonRawPixels *scene,
                            unsigned w, unsigned h,
                            unsigned *roi_x, unsigned *roi_y,
                            unsigned *roi_w, unsigned *roi_h)
{
    *roi_x = 0; *roi_y = 0;
    *roi_w = p->width; *roi_h = p->height;
    if (scene && scene->width && scene->height && w && h &&
        ((uint64_t)p->width * 2 > (uint64_t)p->height * 5 ||
         (uint64_t)p->height * 2 > (uint64_t)p->width * 5) &&
        (uint64_t)w * 2 <= (uint64_t)h * 5 &&
        (uint64_t)h * 2 <= (uint64_t)w * 5) {
        uint64_t lhs = (uint64_t)w * scene->height;
        uint64_t rhs = (uint64_t)h * scene->width;
        if (lhs > rhs) {
            uint64_t num = (uint64_t)p->height * rhs;
            unsigned rh = (unsigned)(((num + lhs) / (2ULL * lhs)) * 2ULL);
            if (rh < 2) { rh = 2; }
            if (rh > p->height) { rh = p->height; }
            *roi_y = ((p->height - rh) / 2) & ~1U;
            *roi_h = rh;
        } else if (lhs < rhs) {
            uint64_t num = (uint64_t)p->width * lhs;
            unsigned rw = (unsigned)(((num + rhs) / (2ULL * rhs)) * 2ULL);
            if (rw < 2) { rw = 2; }
            if (rw > p->width) { rw = p->width; }
            *roi_x = ((p->width - rw) / 2) & ~1U;
            *roi_w = rw;
        }
    }
    if (!f) {
        return;
    }
    unsigned src_w = f[0x18 / 4], src_h = f[0x1c / 4];
    unsigned scale_x = f[0x10 / 4], scale_y = f[0x14 / 4];
    unsigned shift = f[0x20 / 4];
    unsigned crop_x = f[0x24 / 4], crop_y = f[0x28 / 4];
    if (!src_w || !src_h || !scale_x || !scale_y || shift > 7 || !w || !h) {
        return;
    }
    uint64_t phase_x = f[0x08 / 4], phase_y = f[0x0c / 4];
    uint64_t x0 = crop_x + ((phase_x << shift) >> 14);
    uint64_t x1 = crop_x + (((phase_x + (uint64_t)(w - 1) * scale_x) << shift) >> 14) + 1;
    uint64_t y0 = crop_y + ((phase_y << shift) >> 14);
    uint64_t y1 = crop_y + (((phase_y + (uint64_t)(h - 1) * scale_y) << shift) >> 14) + 1;
    if (x0 >= src_w || y0 >= src_h) {
        return;
    }
    if (x1 > src_w) { x1 = src_w; }
    if (y1 > src_h) { y1 = src_h; }
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    uint64_t span_x = x1 - x0, span_y = y1 - y0;
    if (!crop_x && !crop_y && span_x * 100 >= (uint64_t)src_w * 98 &&
        span_y * 100 >= (uint64_t)src_h * 98) {
        return;
    }
    unsigned base_x = *roi_x, base_y = *roi_y, base_w = *roi_w, base_h = *roi_h;
    unsigned rx = base_x + (unsigned)((x0 * base_w / src_w) & ~1U);
    unsigned ry = base_y + (unsigned)((y0 * base_h / src_h) & ~1U);
    unsigned rw = (unsigned)(((span_x * base_w + src_w) / (2ULL * src_w)) * 2ULL);
    unsigned rh = (unsigned)(((span_y * base_h + src_h) / (2ULL * src_h)) * 2ULL);
    if (rw < 2) { rw = 2; }
    if (rh < 2) { rh = 2; }
    if (rx + rw > base_x + base_w) { rw = (base_x + base_w - rx) & ~1U; }
    if (ry + rh > base_y + base_h) { rh = (base_y + base_h - ry) & ~1U; }
    if (rw >= 2 && rh >= 2) {
        *roi_x = rx; *roi_y = ry; *roi_w = rw; *roi_h = rh;
    }
}

/* Recording magnifier: F1 describes the subwindow, but its Q14 origin
 * is absolute in the common ISP input. Use F3 only as a read-only
 * reference when it is an uncropped 1:1 copy of that entire input.
 * The programmed span includes scaler edge pixels, including the OG
 * aspect correction. Do not recalculate it from the LCD aspect ratio. */
static inline void nikon_raw_lv_roi(const uint32_t *f, const uint32_t *main_f,
                                    const NikonRawPixels *p, const NikonRawPixels *scene,
                                    unsigned w, unsigned h, unsigned *rx, unsigned *ry,
                                    unsigned *rw, unsigned *rh)
{
    if (main_f && !main_f[2] && !main_f[3] && main_f[4] == 16384 &&
        main_f[5] == 16384 && !main_f[8] && !main_f[9] && !main_f[10] &&
        main_f[6] == main_f[11] && main_f[7] == main_f[12] &&
        !f[8] && !f[9] && !f[10] && f[4] && f[5] && f[6] && f[7] &&
        f[6] < main_f[6] && f[7] < main_f[7] &&
        (f[2] >> 14) <= main_f[6] - f[6] && (f[3] >> 14) <= main_f[7] - f[7]) {
        unsigned x = f[2] >> 14, y = f[3] >> 14;
        nikon_raw_f_roi(NULL, p, scene, w, h, rx, ry, rw, rh);
        unsigned dx = ((uint64_t)x * *rw / main_f[6]) & ~1U;
        unsigned dy = ((uint64_t)y * *rh / main_f[7]) & ~1U;
        unsigned width = ((uint64_t)f[6] * *rw / main_f[6] + 1) & ~1U;
        unsigned height = ((uint64_t)f[7] * *rh / main_f[7] + 1) & ~1U;
        if (width && height && dx + width <= *rw && dy + height <= *rh) {
            *rx += dx;
            *ry += dy;
            *rw = width;
            *rh = height;
        }
        return;
    }
    nikon_raw_f_roi(f, p, scene, w, h, rx, ry, rw, rh);
}

#define NIKON_YUV_ROWS_STEP 32  /* even: 4:2:0 chroma takes two rows */
typedef struct NikonYuvRows {
    const NikonRawPixels *p;
    const unsigned *sx_lut, *sy_lut;
    void *data, *uv;
    unsigned w, stride;
    bool uv_half;
} NikonYuvRows;

static void nikon_yuv_rows(void *opaque, unsigned begin, unsigned end)
{
    const NikonYuvRows *c = opaque;
    const unsigned *sx_lut = c->sx_lut, *sy_lut = c->sy_lut;
    const uint16_t *samples = c->p->samples;
    const uint8_t *tone = c->p->tone;
    uint8_t *data = c->data, *uv = c->uv;
    unsigned pw = c->p->width, w = c->w, stride = c->stride;
    unsigned dymax = c->uv_half ? 2 : 1;
    unsigned count = 2 * dymax;
    unsigned half_count = count / 2;
    for (unsigned y = begin; y < end; y += dymax) {
        uint8_t *uv_row = uv + (size_t)(y / dymax) * stride;
        for (unsigned x = 0; x < w; x += 2) {
            unsigned sums[3] = {0, 0, 0};
            for (unsigned dy = 0; dy < dymax; dy++) {
                const uint16_t *row0 = samples + (size_t)sy_lut[y + dy] * pw;
                const uint16_t *row1 = row0 + pw;
                uint8_t *y_row = data + (size_t)(y + dy) * stride;
                for (unsigned dx = 0; dx < 2; dx++) {
                    unsigned sx = sx_lut[x + dx];
                    unsigned r = tone[row0[sx]];
                    unsigned g = tone[((unsigned)row0[sx + 1] + row1[sx] + 1) >> 1];
                    unsigned b = tone[row1[sx + 1]];
                    y_row[x + dx] = (77 * r + 150 * g + 29 * b + 128) >> 8;
                    sums[0] += r; sums[1] += g; sums[2] += b;
                }
            }
            int red = (sums[0] + half_count) / count;
            int green = (sums[1] + half_count) / count;
            int blue = (sums[2] + half_count) / count;
            uv_row[x] = CLAMP(((-43 * red - 85 * green + 128 * blue + 128) >> 8) + 128, 0, 255);
            uv_row[x + 1] = CLAMP(((128 * red - 107 * green - 21 * blue + 128) >> 8) + 128, 0, 255);
        }
    }
}

/* MVD reads only the Y plane. Use the same cell sampling, tone and luma
 * rounding as NV12/NV16, without calculating or retaining chroma. */
static void nikon_luma_rows(void *opaque, unsigned begin, unsigned end)
{
    const NikonYuvRows *c = opaque;
    const uint8_t *tone = c->p->tone;
    unsigned pw = c->p->width;
    for (unsigned y = begin; y < end; y++) {
        const uint16_t *row0 = c->p->samples + (size_t)c->sy_lut[y] * pw;
        const uint16_t *row1 = row0 + pw;
        uint8_t *out = (uint8_t *)c->data + (size_t)y * c->stride;
        for (unsigned x = 0; x < c->w; x++) {
            unsigned sx = c->sx_lut[x];
            unsigned r = tone[row0[sx]];
            unsigned g = tone[((unsigned)row0[sx + 1] + row1[sx] + 1) >> 1];
            unsigned b = tone[row1[sx + 1]];
            out[x] = (77 * r + 150 * g + 29 * b + 128) >> 8;
        }
    }
}

/* Full-range BT.601 functional output from an even-phase RGGB Bayer ROI.
 * uv_half=true is NV12; false is NV16. Padding is initialized, source immutable. */
static uint8_t *nikon_raw_pixels_convert(const NikonRawPixels *p,
                                         unsigned roi_x, unsigned roi_y,
                                         unsigned roi_w, unsigned roi_h,
                                         unsigned w, unsigned h,
                                         unsigned stride, bool uv_half,
                                         bool luma_only)
{
    /* up to 8192x4320 (ZR H.265 5.4K = 5376x3024 is 16.3 MB of luma) */
    if (!p || !w || !h || ((w | h | stride) & 1) || w > 8192 || h > 4320 ||
        stride < w || stride > 8192 || (uint64_t)stride * h > 64 * MiB) {
        return NULL;
    }
    if (!roi_w || !roi_h || ((roi_x | roi_y | roi_w | roi_h) & 1) ||
        roi_x > p->width || roi_w > p->width - roi_x ||
        roi_y > p->height || roi_h > p->height - roi_y) {
        return NULL;
    }
    int64_t t0 = g_get_monotonic_time();
    size_t ybytes = (size_t)stride * h;
    size_t uvbytes = luma_only ? 0 : ybytes / (uv_half ? 2 : 1);
    uint8_t *data = g_malloc(ybytes + uvbytes);
    uint8_t *uv = data + ybytes;
    if (stride > w) {
        memset(data, 0, ybytes);
        if (uvbytes) { memset(uv, 128, uvbytes); }
    }
    g_autofree unsigned *sx_lut = g_new(unsigned, w);
    g_autofree unsigned *sy_lut = g_new(unsigned, h);
    unsigned rw2 = roi_w / 2, rh2 = roi_h / 2;
    for (unsigned x = 0; x < w; x++) {
        sx_lut[x] = roi_x + MIN(rw2 - 1, (uint64_t)x * rw2 / w) * 2;
    }
    for (unsigned y = 0; y < h; y++) {
        sy_lut[y] = roi_y + MIN(rh2 - 1, (uint64_t)y * rh2 / h) * 2;
    }
    NikonYuvRows rows = { .p = p, .sx_lut = sx_lut, .sy_lut = sy_lut, .data = data, .uv = uv,
        .w = w, .stride = stride, .uv_half = uv_half };
    nikon_rows_run(luma_only ? nikon_luma_rows : nikon_yuv_rows,
                   &rows, h, NIKON_YUV_ROWS_STEP);
    nikon_perf_raw_yuv_us += (uint64_t)(g_get_monotonic_time() - t0);
    nikon_perf_raw_yuv_frames++;
    return data;
}

static uint8_t *nikon_raw_pixels_yuv_roi(const NikonRawPixels *p,
                                         unsigned roi_x, unsigned roi_y,
                                         unsigned roi_w, unsigned roi_h,
                                         unsigned w, unsigned h,
                                         unsigned stride, bool uv_half)
{
    return nikon_raw_pixels_convert(p, roi_x, roi_y, roi_w, roi_h,
                                    w, h, stride, uv_half, false);
}

static inline uint8_t *nikon_raw_pixels_luma(const NikonRawPixels *p, unsigned w,
                                             unsigned h, unsigned stride)
{
    if (!p) { return NULL; }
    return nikon_raw_pixels_convert(p, 0, 0, p->width, p->height, w, h, stride, true, true);
}

static inline uint8_t *nikon_raw_pixels_yuv(const NikonRawPixels *p, unsigned w,
                                            unsigned h, unsigned stride, bool uv_half)
{
    if (!p) { return NULL; }
    return nikon_raw_pixels_yuv_roi(p, 0, 0, p->width, p->height, w, h, stride, uv_half);
}

static void nikon_yuv10_rows(void *opaque, unsigned begin, unsigned end)
{
    const NikonYuvRows *c = opaque;
    const unsigned *sx_lut = c->sx_lut, *sy_lut = c->sy_lut;
    const uint16_t *samples = c->p->samples;
    const uint16_t *tone10 = c->p->tone10;
    uint16_t *data = c->data, *uv = c->uv;
    unsigned pw = c->p->width, w = c->w;
    for (unsigned y = begin; y < end; y += 2) {
        uint16_t *uv_row = uv + (size_t)(y / 2) * w;
        for (unsigned x = 0; x < w; x += 2) {
            unsigned sums[3] = {0, 0, 0};
            for (unsigned dy = 0; dy < 2; dy++) {
                const uint16_t *row0 = samples + (size_t)sy_lut[y + dy] * pw;
                const uint16_t *row1 = row0 + pw;
                uint16_t *y_row = data + (size_t)(y + dy) * w;
                for (unsigned dx = 0; dx < 2; dx++) {
                    unsigned sx = sx_lut[x + dx];
                    unsigned r = tone10[row0[sx]];
                    unsigned g = tone10[((unsigned)row0[sx + 1] + row1[sx] + 1) >> 1];
                    unsigned b = tone10[row1[sx + 1]];
                    y_row[x + dx] = (77 * r + 150 * g + 29 * b + 128) >> 8;
                    sums[0] += r; sums[1] += g; sums[2] += b;
                }
            }
            int red = (sums[0] + 2) >> 2;
            int green = (sums[1] + 2) >> 2;
            int blue = (sums[2] + 2) >> 2;
            uv_row[x] = CLAMP(((-43 * red - 85 * green + 128 * blue + 128) >> 8) + 512, 0, 1023);
            uv_row[x + 1] = CLAMP(((128 * red - 107 * green - 21 * blue + 128) >> 8) + 512, 0, 1023);
        }
    }
}

/* Full-range functional BT.601 NV12 samples in host uint16_t containers from an
 * even-phase RGGB Bayer ROI. Tone mapping and chroma reduction retain ten component
 * bits throughout; this is authored functional processing, not the original Nikon ISP. */
static uint16_t *nikon_raw_pixels_yuv10_roi(const NikonRawPixels *p,
                                            unsigned roi_x, unsigned roi_y,
                                            unsigned roi_w, unsigned roi_h,
                                            unsigned w, unsigned h)
{
    if (!p || !p->tone10 || !w || !h || ((w | h) & 1) ||
        w > 8192 || h > 4320 || (uint64_t)w * h > 64 * MiB) {
        return NULL;
    }
    if (!roi_w || !roi_h || ((roi_x | roi_y | roi_w | roi_h) & 1) ||
        roi_x > p->width || roi_w > p->width - roi_x ||
        roi_y > p->height || roi_h > p->height - roi_y) {
        return NULL;
    }
    int64_t t0 = g_get_monotonic_time();
    size_t ycount = (size_t)w * h;
    uint16_t *data = g_new(uint16_t, ycount + ycount / 2);
    uint16_t *uv = data + ycount;
    g_autofree unsigned *sx_lut = g_new(unsigned, w);
    g_autofree unsigned *sy_lut = g_new(unsigned, h);
    unsigned rw2 = roi_w / 2, rh2 = roi_h / 2;
    for (unsigned x = 0; x < w; x++) {
        sx_lut[x] = roi_x + MIN(rw2 - 1, (uint64_t)x * rw2 / w) * 2;
    }
    for (unsigned y = 0; y < h; y++) {
        sy_lut[y] = roi_y + MIN(rh2 - 1, (uint64_t)y * rh2 / h) * 2;
    }
    NikonYuvRows rows = { .p = p, .sx_lut = sx_lut, .sy_lut = sy_lut, .data = data, .uv = uv, .w = w };
    nikon_rows_run(nikon_yuv10_rows, &rows, h, NIKON_YUV_ROWS_STEP);
    nikon_perf_raw_yuv_us += (uint64_t)(g_get_monotonic_time() - t0);
    nikon_perf_raw_yuv_frames++;
    return data;
}

static inline uint16_t *nikon_raw_pixels_yuv10(const NikonRawPixels *p, unsigned w,
                                               unsigned h)
{
    if (!p) { return NULL; }
    return nikon_raw_pixels_yuv10_roi(p, 0, 0, p->width, p->height, w, h);
}

/* A picture of another size with 14-bit samples, nearest cell of an even-phase ROI. */
typedef struct NikonCellRows {
    const NikonRawPixels *from;
    uint16_t *to;
    const unsigned *sx_lut;
    const uint16_t *value;          /* NULL: 14 bits already */
    unsigned width, height, roi_y, roi_h;
} NikonCellRows;

static void nikon_cell_rows(void *opaque, unsigned begin, unsigned end)
{
    const NikonCellRows *c = opaque;
    for (unsigned y = begin; y < end; y++) {
        unsigned sy = c->roi_y + (uint64_t)(y / 2) * (c->roi_h / 2) / (c->height / 2) * 2 + (y & 1);
        const uint16_t *from = c->from->samples + (size_t)sy * c->from->width;
        uint16_t *to = c->to + (size_t)y * c->width;
        if (c->value) {
            for (unsigned x = 0; x < c->width; x++) { to[x] = c->value[from[c->sx_lut[x]]]; }
        } else {
            for (unsigned x = 0; x < c->width; x++) { to[x] = MIN(16383, from[c->sx_lut[x]]); }
        }
    }
}

static NikonRawPixels *nikon_raw_pixels_cells14(const NikonRawPixels *from, unsigned roi_x, unsigned roi_y,
    unsigned roi_w, unsigned roi_h, unsigned width, unsigned height)
{
    NikonRawPixels *p = nikon_raw_pixels_alloc(width, height, 0, 16383);
    if (!p) { return NULL; }
    g_autofree unsigned *sx_lut = g_new(unsigned, width);
    for (unsigned x = 0; x < width; x++) {
        sx_lut[x] = roi_x + (uint64_t)(x / 2) * (roi_w / 2) / (width / 2) * 2 + (x & 1);
    }
    g_autofree uint16_t *value = NULL;
    if (from->white != 16383) {
        value = g_new(uint16_t, 65536);
        for (unsigned i = 0; i < 65536; i++) {
            value[i] = MIN(16383, ((uint64_t)i * 16383 + from->white / 2) / from->white);
        }
    }
    NikonCellRows rows = { .from = from, .to = p->samples, .sx_lut = sx_lut, .value = value,
        .width = width, .height = height, .roi_y = roi_y, .roi_h = roi_h };
    nikon_rows_run(nikon_cell_rows, &rows, height, 64);
    return p;
}

static void nikon_raw_pixels_free(NikonRawPixels *p)
{
    if (!p) { return; }
    g_free(p->samples); g_free(p->tone); g_free(p->tone10); g_free(p);
}
