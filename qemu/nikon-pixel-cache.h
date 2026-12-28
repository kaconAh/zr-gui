/* SPDX-License-Identifier: GPL-2.0-or-later */
/* LCD composition and histogram bins with memory of their last input. A
 * result is reused only when memcmp() shows the same input bytes and
 * parameters, never on a generation guess, so a hit equals a new computation.
 * tests/test_pixel_cache.py compares both with the per-pixel definitions. */
#ifndef NIKON_PIXEL_CACHE_H
#define NIKON_PIXEL_CACHE_H

#define NIKON_PREVIEW_GRID_BYTES (17 * 17 * 17 * 6)

typedef struct NikonScanoutInput {
    unsigned width, height;
    const uint8_t *yyuv, *alpha;        /* width * 2 and width bytes per row */
    int matrix[9];
    /* Direct NV12/NV16 plane behind the graphics layer, or NULL. */
    const uint8_t *video;
    unsigned video_stride, video_width, video_height, video_left, video_top;
    bool video_nv16;
    const uint8_t *grid;                /* preview LUT or NULL */
} NikonScanoutInput;

typedef struct NikonPixelCache {
    bool off;
    /* scanout: last input, background of the video plane, composed rows */
    NikonScanoutInput key;
    uint8_t *yyuv, *alpha, *video, *grid;
    uint32_t *background, *base;
    uint8_t *background_ok, *base_ok, *chroma_same, *dirty;
    struct { uint32_t yuv, rgb; } *lut;  /* memo of converted video colours */
    uint64_t rows_reused, rows_composed, video_rows_reused, video_rows_converted;
    /* histogram */
    uint8_t *histogram_input;
    size_t histogram_bytes;
    unsigned histogram_key[6];
    int histogram_matrix[9];
    uint32_t (*histogram)[256];
    uint64_t histogram_reused, histogram_computed;
} NikonPixelCache;

#define NIKON_VIDEO_MEMO 8192

static void nikon_pixel_cache_free(NikonPixelCache *c)
{
    g_free(c->yyuv); g_free(c->alpha); g_free(c->video); g_free(c->grid);
    g_free(c->background); g_free(c->base); g_free(c->lut);
    g_free(c->background_ok); g_free(c->base_ok); g_free(c->chroma_same); g_free(c->dirty);
    g_free(c->histogram_input); g_free(c->histogram);
    bool off = c->off;
    memset(c, 0, sizeof(*c));
    c->off = off;
}

static void nikon_scanout_forget(NikonPixelCache *c, const NikonScanoutInput *in)
{
    size_t pixels = (size_t)in->width * in->height;
    size_t video = (size_t)in->video_stride * in->video_height;
    c->yyuv = g_realloc(c->yyuv, pixels * 2);
    c->alpha = g_realloc(c->alpha, pixels);
    c->base = g_realloc(c->base, pixels * 4);
    c->video = g_realloc(c->video, video * 2 + 1);
    c->background = g_realloc(c->background, (size_t)in->video_width * in->video_height * 4 + 1);
    c->base_ok = g_realloc(c->base_ok, in->height);
    c->dirty = g_realloc(c->dirty, in->height);
    c->background_ok = g_realloc(c->background_ok, in->video_height + 1);
    c->chroma_same = g_realloc(c->chroma_same, in->video_height + 1);
    c->grid = g_realloc(c->grid, NIKON_PREVIEW_GRID_BYTES);
    c->lut = g_realloc(c->lut, NIKON_VIDEO_MEMO * sizeof(*c->lut));
    memset(c->base_ok, 0, in->height);
    memset(c->dirty, 0, in->height);
    memset(c->background_ok, 0, in->video_height + 1);
}

static void nikon_scanout_background_row(NikonPixelCache *c, const NikonScanoutInput *in,
                                         const uint8_t *restrict luma,
                                         const uint8_t *restrict chroma, uint32_t *restrict out)
{
    if (!in->grid) {
        for (unsigned x = 0; x < in->video_width / 2; x++) {
            int u = chroma[x * 2] - 128, v = chroma[x * 2 + 1] - 128;
            int r = (359 * v + 128) >> 8, g = (88 * u + 183 * v + 128) >> 8, b = (454 * u + 128) >> 8;
            for (unsigned k = 0; k < 2; k++) {
                int y = luma[x * 2 + k];
                int red = y + r, green = y - g, blue = y + b;
                red = red < 0 ? 0 : red > 255 ? 255 : red;
                green = green < 0 ? 0 : green > 255 ? 255 : green;
                blue = blue < 0 ? 0 : blue > 255 ? 255 : blue;
                out[x * 2 + k] = red << 16 | green << 8 | blue;
            }
        }
        return;
    }
    for (unsigned x = 0; x < in->video_width; x++) {
        const uint8_t *uv = chroma + (x & ~1U);
        /* bit 24 tells a used entry from an empty one */
        uint32_t yuv = 1U << 24 | luma[x] << 16 | uv[0] << 8 | uv[1];
        __auto_type e = &c->lut[(yuv * 0x9e3779b1U) >> 19];
        if (e->yuv != yuv) {
            int y = luma[x], u = uv[0] - 128, v = uv[1] - 128;
            int rgb[3] = {
                CLAMP(y + ((359 * v + 128) >> 8), 0, 255),
                CLAMP(y - ((88 * u + 183 * v + 128) >> 8), 0, 255),
                CLAMP(y + ((454 * u + 128) >> 8), 0, 255),
            };
            preview_apply(in->grid, rgb);
            e->yuv = yuv;
            e->rgb = rgb[0] << 16 | rgb[1] << 8 | rgb[2];
        }
        out[x] = e->rgb;
    }
}

/* Straight alpha over the background: exact at 0 and 255 as well. */
static void nikon_scanout_compose_row(const int *m, unsigned width, const uint8_t *restrict yyuv,
                                      const uint8_t *restrict alpha,
                                      const uint32_t *restrict background, uint32_t *restrict out)
{
    int m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5];
    int m6 = m[6], m7 = m[7], m8 = m[8];
    for (unsigned x = 0; x < width; x++) {
        const uint8_t *pair = yyuv + (x & ~1U) * 2;
        int y = pair[x & 1], u = pair[2] - 128, v = pair[3] - 128, a = alpha[x], b = 255 - a;
        int red = (m0 * y + m1 * u + m2 * v + 32) >> 6;
        int green = (m3 * y + m4 * u + m5 * v + 32) >> 6;
        int blue = (m6 * y + m7 * u + m8 * v + 32) >> 6;
        uint32_t bg = background[x];
        red = red < 0 ? 0 : red > 255 ? 255 : red;
        green = green < 0 ? 0 : green > 255 ? 255 : green;
        blue = blue < 0 ? 0 : blue > 255 ? 255 : blue;
        red = (unsigned)(red * a + (int)(bg >> 16 & 255) * b + 127) / 255;
        green = (unsigned)(green * a + (int)(bg >> 8 & 255) * b + 127) / 255;
        blue = (unsigned)(blue * a + (int)(bg & 255) * b + 127) / 255;
        out[x] = 0xff000000U | red << 16 | green << 8 | blue;
    }
}

/* True when any of the bytes differs from value. */
static inline bool nikon_any_other(const uint8_t *p, uint8_t value, size_t n)
{
    uint8_t other = 0;
    for (size_t i = 0; i < n; i++) {
        other |= p[i] ^ value;
    }
    return other;
}

/* Compares and, when different, remembers one row. */
static inline bool nikon_row_same(uint8_t *seen, const uint8_t *now, size_t bytes)
{
    if (!memcmp(seen, now, bytes)) {
        return true;
    }
    memcpy(seen, now, bytes);
    return false;
}

/* A changed base row needs one RGB update. An overlay needs a second
 * update even if it disappears or moves on the next scan. */
static inline void nikon_scanout_overlay(NikonPixelCache *c, unsigned top, unsigned height)
{
    memset(c->dirty + top, 2, height);
}

static void nikon_scanout_compose(NikonPixelCache *c, const NikonScanoutInput *in,
                                  uint8_t *surface, size_t surface_stride)
{
    NikonScanoutInput key = *in;
    key.yyuv = key.alpha = NULL;
    /* only presence counts here; the bytes are compared below */
    key.video = in->video ? (const uint8_t *)1 : NULL;
    key.grid = in->video && in->grid ? (const uint8_t *)1 : NULL;
    if (!in->video) {
        key.video_stride = key.video_width = key.video_height = key.video_left = key.video_top = 0;
        key.video_nv16 = false;
    }
#define SAME(f) (c->key.f == key.f)
    bool known = !c->off && c->base && SAME(width) && SAME(height) && SAME(video) && SAME(grid) &&
        SAME(video_stride) && SAME(video_width) && SAME(video_height) && SAME(video_left) &&
        SAME(video_top) && SAME(video_nv16) && !memcmp(c->key.matrix, key.matrix, sizeof(key.matrix));
#undef SAME
    if (!known) {
        nikon_scanout_forget(c, &key);
        c->key = key;
    }
    if (key.grid && (!known || memcmp(c->grid, in->grid, NIKON_PREVIEW_GRID_BYTES))) {
        memcpy(c->grid, in->grid, NIKON_PREVIEW_GRID_BYTES);
        memset(c->lut, 0, NIKON_VIDEO_MEMO * sizeof(*c->lut));
        memset(c->background_ok, 0, key.video_height);
    }
    NikonScanoutInput use = key;
    use.grid = key.grid ? in->grid : NULL;
    size_t plane = (size_t)key.video_stride * key.video_height;
    unsigned halve = key.video_nv16 ? 1 : 2;
    for (unsigned y = 0; y < key.video_height; y += halve) {
        size_t at = plane + (size_t)(y / halve) * key.video_stride;
        c->chroma_same[y / halve] = nikon_row_same(c->video + at, in->video + at, key.video_width) && known;
    }
    g_autofree uint32_t *behind = g_new0(uint32_t, key.width);
    for (unsigned y = 0; y < key.height; y++) {
        const uint8_t *yyuv = in->yyuv + (size_t)y * key.width * 2;
        const uint8_t *alpha = in->alpha + (size_t)y * key.width;
        uint32_t *base = c->base + (size_t)y * key.width;
        unsigned row = y - key.video_top;
        bool video = key.video && y >= key.video_top && row < key.video_height;
        bool same = nikon_row_same(c->yyuv + (size_t)y * key.width * 2, yyuv, key.width * 2);
        same &= nikon_row_same(c->alpha + (size_t)y * key.width, alpha, key.width);
        same &= c->base_ok[y];
        if (video && !nikon_any_other(alpha, 255, key.width)) {
            /* Opaque graphics hide the video. Its row is not looked at, so a
             * chroma change noted above must not be lost. */
            c->background_ok[row] &= c->chroma_same[row / halve];
            video = false;
        }
        if (video) {
            const uint8_t *luma = in->video + (size_t)row * key.video_stride;
            uint32_t *background = c->background + (size_t)row * key.video_width;
            bool still = nikon_row_same(c->video + (size_t)row * key.video_stride, luma, key.video_width);
            if (!still || !c->chroma_same[row / halve] || !c->background_ok[row]) {
                nikon_scanout_background_row(c, &use, luma, in->video + plane +
                                             (size_t)(row / halve) * key.video_stride, background);
                c->background_ok[row] = 1;
                c->video_rows_converted++;
                same = false;
            } else {
                c->video_rows_reused++;
            }
            if (!same) {
                memcpy(behind + key.video_left, background, key.video_width * 4);
            }
        }
        if (same) {
            c->rows_reused++;
            c->dirty[y] = c->dirty[y] == 2;
        } else {
            static const uint32_t black[8192];
            nikon_scanout_compose_row(key.matrix, key.width, yyuv, alpha, video ? behind : black, base);
            c->base_ok[y] = 1;
            c->rows_composed++;
            c->dirty[y] = 1;
        }
        memcpy(surface + y * surface_stride, base, key.width * 4);
    }
}

/* ---- histogram ---- */
/* nikon_rows_run() of nikon-host-rows.h, included before this file */
#define NIKON_HISTOGRAM_STEP 64

typedef struct NikonHistogramRows {
    const uint8_t *y, *uv;
    unsigned w, stride, planes;
    bool half, matrix, luma;
    const int *m;
    uint32_t (*parts)[3][256];          /* one set of bins for each piece of rows */
} NikonHistogramRows;

static void nikon_histogram_rows(void *opaque, unsigned begin, unsigned end)
{
    const NikonHistogramRows *c = opaque;
    const uint8_t *y = c->y, *uv = c->uv;
    unsigned w = c->w, stride = c->stride, planes = c->planes;
    bool half = c->half, matrix = c->matrix, luma = c->luma;
    const int *m = c->m;
    uint32_t (*bins)[256] = c->parts[begin / NIKON_HISTOGRAM_STEP];
    g_autofree uint8_t *line = g_malloc(3 * (size_t)(w + 1));
    for (unsigned row = begin; row < end; row++) {
        const uint8_t *restrict luma_row = y + (size_t)row * stride;
        const uint8_t *restrict chroma = uv + (size_t)(row / (half ? 2 : 1)) * stride;
        if (luma) {
            for (unsigned x = 0; x < w; x++) {
                bins[0][luma_row[x]]++;
            }
            continue;
        }
        for (unsigned ch = 0; ch < 3; ch++) {
            uint8_t *restrict out = line + ch * (size_t)(w + 1);
            if (!(planes & (1u << ch))) {
                continue;
            }
            int my = matrix ? m[3 * ch] : 256;
            int mu = matrix ? m[3 * ch + 1] : 0, mv = matrix ? m[3 * ch + 2] : 0;
            for (unsigned x = 0; x < w; x++) {
                int u = chroma[x & ~1u] - 128, v = chroma[(x & ~1u) + 1] - 128;
                int value;
                if (matrix) {
                    value = (my * luma_row[x] + mu * u + mv * v + 128) >> 8;
                } else {
                    value = luma_row[x] + (ch == 0 ? (359 * v) / 256 :
                                           ch == 1 ? -((88 * u + 183 * v) / 256) : (454 * u) / 256);
                }
                out[x] = value < 0 ? 0 : value > 255 ? 255 : value;
            }
            for (unsigned x = 0; x < w; x++) {
                bins[ch][out[x]]++;
            }
        }
    }
}

static void nikon_histogram_bins(const uint8_t *y, const uint8_t *uv, unsigned w, unsigned h,
                                 unsigned stride, bool half, bool matrix, bool luma,
                                 unsigned planes, const int m[9], uint32_t bins[3][256])
{
    unsigned parts = (h + NIKON_HISTOGRAM_STEP - 1) / NIKON_HISTOGRAM_STEP;
    NikonHistogramRows rows = { .y = y, .uv = uv, .w = w, .stride = stride, .planes = planes,
        .half = half, .matrix = matrix, .luma = luma, .m = m };
    rows.parts = (void *)g_new0(uint32_t, (size_t)parts * 3 * 256);
    nikon_rows_run(nikon_histogram_rows, &rows, h, NIKON_HISTOGRAM_STEP);
    memset(bins, 0, 3 * sizeof(bins[0]));
    for (unsigned n = 0; n < parts; n++) {
        for (unsigned i = 0; i < 3 * 256; i++) {
            bins[i / 256][i % 256] += rows.parts[n][i / 256][i % 256];
        }
    }
    g_free(rows.parts);
    /* 24-bit saturating counters */
    for (unsigned i = 0; i < 3 * 256; i++) {
        bins[i / 256][i % 256] = MIN(bins[i / 256][i % 256], 0xffffffu);
    }
}

static void nikon_histogram(NikonPixelCache *c, const uint8_t *y, const uint8_t *uv, unsigned w,
                            unsigned h, unsigned stride, bool half, bool matrix, bool luma,
                            unsigned planes, const int m[9], uint32_t bins[3][256])
{
    if (!w || !h) {
        memset(bins, 0, 3 * sizeof(bins[0]));
        return;
    }
    /* exactly up to the last byte that a bin depends on */
    size_t luma_bytes = (size_t)stride * (h - 1) + w;
    size_t chroma_bytes = luma ? 0 : (size_t)stride * ((h - 1) / (half ? 2 : 1)) + w + (w & 1);
    unsigned key[6] = { w, h, stride, half, matrix * 2 + luma, planes };
    if (!c->off && c->histogram && !memcmp(c->histogram_key, key, sizeof(key)) &&
        !memcmp(c->histogram_matrix, m, sizeof(c->histogram_matrix)) &&
        c->histogram_bytes == luma_bytes + chroma_bytes && !memcmp(c->histogram_input, y, luma_bytes) &&
        !memcmp(c->histogram_input + luma_bytes, uv, chroma_bytes)) {
        c->histogram_reused++;
        memcpy(bins, c->histogram, 3 * sizeof(bins[0]));
        return;
    }
    nikon_histogram_bins(y, uv, w, h, stride, half, matrix, luma, planes, m, bins);
    c->histogram_computed++;
    if (c->off) {
        return;
    }
    if (!c->histogram) {
        c->histogram = g_malloc(3 * sizeof(bins[0]));
    }
    c->histogram_input = g_realloc(c->histogram_input, luma_bytes + chroma_bytes + 1);
    memcpy(c->histogram_input, y, luma_bytes);
    memcpy(c->histogram_input + luma_bytes, uv, chroma_bytes);
    c->histogram_bytes = luma_bytes + chroma_bytes;
    memcpy(c->histogram_key, key, sizeof(key));
    memcpy(c->histogram_matrix, m, sizeof(c->histogram_matrix));
    memcpy(c->histogram, bins, 3 * sizeof(bins[0]));
}
#endif
