/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host LCD only. Sample native 17-cube red-fastest Y/Cb/Cr nodes with
 * trilinear interpolation. The synthetic source is display RGB, not Log3G10.
 * This models switching and relative color bands, not sensor calibration. */
#define WL_LUT_BYTES (17 * 17 * 17 * 6)
typedef struct WlPreviewLut {
    uint8_t data[WL_LUT_BYTES];
    uint64_t y, uv, frame, generation, request;
    unsigned width, height, pitch;
} WlPreviewLut;

/* Only completed NV12 writes are candidates. A lost history entry
 * cannot extend a binding. The counter saturates rather than reusing IDs. */
typedef struct WlRawWrite {
    uint64_t y, uv, id;
    unsigned width, height, pitch;
} WlRawWrite;

typedef struct WlRawHistory {
    WlRawWrite writes[64];      /* C2.00: three outputs with 12 pictures each */
    uint64_t serial;
    bool enabled;
} WlRawHistory;

static inline bool preview_overlap(uint64_t a, uint64_t n, uint64_t b, uint64_t m)
{
    return a <= b ? b - a < n : a - b < m;
}

/* Called before either plane is touched, including failed writes.
 * Both modeled producers prevalidate RAM bounds and sub = 1 or 2. */
static inline void preview_invalidate(WlRawHistory *history, uint64_t y,
                                      uint64_t uv, unsigned h, unsigned pitch,
                                      unsigned sub)
{
    uint64_t n = (uint64_t)pitch * h;

    for (unsigned i = 0; i < G_N_ELEMENTS(history->writes); i++) {
        WlRawWrite *r = &history->writes[i];
        uint64_t m = (uint64_t)r->pitch * r->height;

        if (r->id && (preview_overlap(y, n, r->y, m) ||
                      preview_overlap(y, n, r->uv, m / 2) ||
                      preview_overlap(uv, n / sub, r->y, m) ||
                      preview_overlap(uv, n / sub, r->uv, m / 2))) {
            r->id = 0;
        }
    }
}

static inline void preview_publish(WlRawHistory *history, uint64_t y, uint64_t uv,
                                   unsigned w, unsigned h, unsigned pitch)
{
    if (history->serial != UINT64_MAX) {
        /* A new write already dropped the old one of its buffer. So the entries are
         * the buffers in use, and a held picture stays known for any time. */
        const unsigned n = G_N_ELEMENTS(history->writes);
        unsigned i = history->serial % n;
        for (unsigned k = 0; k < n && history->writes[i].id; k++) {
            unsigned at = (history->serial + k) % n;
            i = history->writes[at].id < history->writes[i].id ? at : i;
        }
        history->writes[i] = (WlRawWrite) {
            .y = y, .uv = uv, .id = ++history->serial,
            .width = w, .height = h, .pitch = pitch,
        };
    }
}

/* The entry for a new job: the one of this picture, else a free one, else the oldest. */
static inline unsigned preview_lut_slot(const WlPreviewLut *luts, unsigned n, uint64_t y)
{
    unsigned oldest = 0;
    for (unsigned i = 0; i < n; i++) {
        if (luts[i].y == y) {
            return i;
        }
        if (luts[i].request < luts[oldest].request) {
            oldest = i;
        }
    }
    return oldest;
}

static inline uint64_t preview_generation(const WlRawHistory *history,
                                          const WlPreviewLut *lut)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(history->writes); i++) {
        const WlRawWrite *r = &history->writes[i];

        if (r->id && r->y == lut->y && r->uv == lut->uv &&
            r->width == lut->width && r->height == lut->height &&
            r->pitch == lut->pitch) {
            return r->id;
        }
    }
    return 0;
}

static inline bool preview_valid_generation(const WlRawHistory *history,
                                            const WlPreviewLut *lut,
                                            uint64_t generation, uint64_t frame,
                                            bool nv16)
{
    if (!history->enabled || nv16 || frame < lut->frame) {
        return false;
    }
    /* A DMA can recycle either plane in the very same RAW tick. Conversely
     * a stopped producer may leave its last complete frame on screen. */
    return lut->generation && lut->generation == generation;
}

static inline bool preview_valid(const WlRawHistory *history,
                                 const WlPreviewLut *lut, uint64_t frame,
                                 bool nv16)
{
    return preview_valid_generation(history, lut, preview_generation(history, lut),
                                    frame, nv16);
}

static inline unsigned preview_mix(unsigned a, unsigned b, unsigned f)
{
    return (a * (255 - f) + b * f + 127) / 255;
}

/* Display RGB to the 12-bit Y/Cb/Cr of the table. */
static inline void preview_sample(const uint8_t *grid, const int rgb[3], int ycc[3])
{
    unsigned f[3], idx = 0;
    for (int i = 2; i >= 0; i--) {
        unsigned n = rgb[i] * 16;
        unsigned base = MIN(n / 255, 15u);
        f[i] = n - base * 255;
        idx = 17 * idx + base;
    }
    const uint8_t *p = grid + idx * 6;
    for (unsigned c = 0; c < 3; c++, p += 2) {
        unsigned v[4];
        for (unsigned i = 0; i < 4; i++) {
            const uint8_t *q = p + (i & 1) * 102 + (i >> 1) * 1734;
            v[i] = preview_mix(lduw_le_p(q), lduw_le_p(q + 6), f[0]);
        }
        ycc[c] = preview_mix(preview_mix(v[0], v[1], f[1]),
                             preview_mix(v[2], v[3], f[1]), f[2]);
    }
}

static inline void preview_apply(const uint8_t *grid, int rgb[3])
{
    int ycc[3];
    preview_sample(grid, rgb, ycc);
    int y = ycc[0], u = ycc[1] - 2048, v = ycc[2] - 2048;
    rgb[0] = CLAMP((256 * y + 359 * v + 2048) >> 12, 0, 255);
    rgb[1] = CLAMP((256 * y - 88 * u - 183 * v + 2048) >> 12, 0, 255);
    rgb[2] = CLAMP((256 * y + 454 * u + 2048) >> 12, 0, 255);
}

/* Convert two rows of an NV12 picture in place, w even. The chroma of a pixel
 * square is the mean of its four results. Functional: the arithmetic of the DSP
 * and its chroma siting are not known. */
static inline void preview_convert_pair(const uint8_t *grid, uint8_t *y0, uint8_t *y1,
                                        uint8_t *uv, unsigned w)
{
    for (unsigned x = 0; x < w; x += 2) {
        uint8_t *luma[4] = { y0 + x, y0 + x + 1, y1 + x, y1 + x + 1 };
        int u = uv[x] - 128, v = uv[x + 1] - 128, sum[2] = { 0, 0 };
        for (unsigned i = 0; i < 4; i++) {
            int l = *luma[i], ycc[3];
            int rgb[3] = {
                CLAMP(l + ((359 * v + 128) >> 8), 0, 255),
                CLAMP(l - ((88 * u + 183 * v + 128) >> 8), 0, 255),
                CLAMP(l + ((454 * u + 128) >> 8), 0, 255),
            };
            preview_sample(grid, rgb, ycc);
            *luma[i] = MIN((ycc[0] + 8) >> 4, 255);
            sum[0] += ycc[1];
            sum[1] += ycc[2];
        }
        uv[x] = MIN((sum[0] + 32) >> 6, 255);
        uv[x + 1] = MIN((sum[1] + 32) >> 6, 255);
    }
}
