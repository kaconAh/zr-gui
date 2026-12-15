/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host LCD only. Sample native 17-cube red-fastest Y/Cb/Cr nodes with
 * trilinear interpolation. The synthetic source is display RGB, not Log3G10.
 * This models switching and relative color bands, not sensor calibration. */
#define WL_LUT_BYTES (17 * 17 * 17 * 6)
typedef struct WlPreviewLut {
    uint8_t data[WL_LUT_BYTES];
    uint64_t y, uv, frame;
    unsigned width, height, pitch;
} WlPreviewLut;

static inline unsigned preview_mix(unsigned a, unsigned b, unsigned f)
{
    return (a * (255 - f) + b * f + 127) / 255;
}

static inline void preview_apply(const uint8_t *grid, int rgb[3])
{
    unsigned f[3], idx = 0;
    for (int i = 2; i >= 0; i--) {
        unsigned n = rgb[i] * 16;
        unsigned base = MIN(n / 255, 15u);
        f[i] = n - base * 255;
        idx = 17 * idx + base;
    }
    const uint8_t *p = grid + idx * 6;
    int ycc[3];
    for (unsigned c = 0; c < 3; c++, p += 2) {
        unsigned v[4];
        for (unsigned i = 0; i < 4; i++) {
            const uint8_t *q = p + (i & 1) * 102 + (i >> 1) * 1734;
            v[i] = preview_mix(lduw_le_p(q), lduw_le_p(q + 6), f[0]);
        }
        ycc[c] = preview_mix(preview_mix(v[0], v[1], f[1]),
                             preview_mix(v[2], v[3], f[1]), f[2]);
    }
    int y = ycc[0], u = ycc[1] - 2048, v = ycc[2] - 2048;
    rgb[0] = CLAMP((256 * y + 359 * v + 2048) >> 12, 0, 255);
    rgb[1] = CLAMP((256 * y - 88 * u - 183 * v + 2048) >> 12, 0, 255);
    rgb[2] = CLAMP((256 * y + 454 * u + 2048) >> 12, 0, 255);
}
