/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Pixel loops of the functional graphics and display models, free of device
 * state so host tests can drive them. Every routine returns exactly the bytes
 * of the per-pixel definition kept in tests/pixel_reference.h: tables, runs
 * and small memos replace repeated work, never precision. */
#ifndef NIKON_GRAPHICS_PIXELS_H
#define NIKON_GRAPHICS_PIXELS_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static inline uint32_t gfx_load32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint64_t gfx_load64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

/* ---- color stage ----
 * Byte-indexed input LUT, signed Q10 matrix, piecewise output LUT. With the
 * matrix sum S (value * 1024) the definition is
 *   floor((base + slope * (S / 1024 - knot) / width) / 16 + 0.5).
 * Every width is a power of two, so this is one shift of an integer. */
typedef struct NikonGfxColor {
    bool identity;
    int32_t matrix[3][3];
    const uint32_t *input[3];
    int32_t slope[3][32];
    int64_t offset[3][32];
    uint32_t last_in, last_out;
    bool last_valid;
} NikonGfxColor;

static const uint16_t nikon_gfx_knots[33] = {
    0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192,
    256, 384, 512, 768, 1024, 1280, 1536, 1792, 2048, 2304,
    2560, 2816, 3072, 3328, 3584, 3840, 4096,
};

static inline int nikon_gfx_signed(uint32_t value, unsigned at, unsigned bits)
{
    return (int32_t)(value << (32 - bits - at)) >> (32 - bits);
}

static inline unsigned nikon_gfx_segment(unsigned v)
{
    if (v < 4) {
        return v;
    }
    if (v >= 1024) {
        return MIN(20 + (v - 1024) / 256, 31);
    }
    /* two segments per octave from 4 to 1023 */
    unsigned top = 31 - __builtin_clz(v);
    return 2 * top + ((v >> (top - 1)) & 1);
}

static inline unsigned nikon_gfx_segment_shift(unsigned segment)
{
    return 14 + __builtin_ctz(nikon_gfx_knots[segment + 1] - nikon_gfx_knots[segment]);
}

/* control is 48/200, matrix 48/201.., tables the six uploaded banks. */
static void nikon_gfx_color_init(NikonGfxColor *c, uint32_t control,
                                 const uint32_t *matrix, uint32_t tables[6][256])
{
    c->identity = !(control & 7);
    c->last_valid = false;
    if (c->identity) {
        return;
    }
    for (unsigned i = 0; i < 3; i++) {
        c->input[i] = tables[i];
        for (unsigned k = 0; k < 3; k++) {
            c->matrix[i][k] = nikon_gfx_signed(matrix[i * 3 + k], 0, 12);
        }
        for (unsigned n = 0; n < 32; n++) {
            uint32_t entry = tables[i + 3][n];
            int64_t width = nikon_gfx_knots[n + 1] - nikon_gfx_knots[n];
            c->slope[i][n] = nikon_gfx_signed(entry, 12, 12);
            c->offset[i][n] = ((int64_t)(entry & 0xfff) + 8) * width * 1024 -
                              (int64_t)c->slope[i][n] * nikon_gfx_knots[n] * 1024;
        }
    }
}

static inline uint32_t nikon_gfx_color(NikonGfxColor *c, uint32_t rgba)
{
    if (c->identity) {
        return rgba;
    }
    uint8_t in[4], out[4];
    uint32_t rgb = rgba;
    memcpy(in, &rgba, 4);
    in[3] = 0;
    memcpy(&rgb, in, 4);
    if (!c->last_valid || c->last_in != rgb) {
        for (unsigned i = 0; i < 3; i++) {
            int64_t sum = (int64_t)c->matrix[i][0] * c->input[0][in[0]] +
                          (int64_t)c->matrix[i][1] * c->input[1][in[1]] +
                          (int64_t)c->matrix[i][2] * c->input[2][in[2]];
            sum = MIN(4096 * 1024, MAX(0, sum));
            unsigned n = nikon_gfx_segment(sum >> 10);
            int64_t v = (sum * c->slope[i][n] + c->offset[i][n]) >> nikon_gfx_segment_shift(n);
            out[i] = MIN(255, MAX(0, v));
        }
        out[3] = 0;
        memcpy(&c->last_out, out, 4);
        c->last_in = rgb;
        c->last_valid = true;
    }
    memcpy(out, &c->last_out, 4);
    memcpy(in, &rgba, 4);
    out[3] = in[3];
    memcpy(&rgba, out, 4);
    return rgba;
}

/* ---- image source ---- */
typedef struct Z9ImageInput {
    const uint8_t *bytes;
    unsigned width, height, stride;
    bool a8, stencil, filter;
    uint8_t paint[4];
    double matrix[9], determinant;
} Z9ImageInput;

static inline bool graphics_image_position(const Z9ImageInput *in, unsigned x, unsigned y,
                                           double *sx, double *sy)
{
    const double *m = in->matrix;
    double tx = x + 0.5 - m[2], ty = y + 0.5 - m[5];
    *sx = (m[4] * tx - m[1] * ty) / in->determinant;
    *sy = (m[0] * ty - m[3] * tx) / in->determinant;
    return *sx >= 0 && *sx < in->width && *sy >= 0 && *sy < in->height;
}

typedef struct NikonGfxTexel {
    unsigned a, b;      /* nearest sample: a only */
    double f;
} NikonGfxTexel;

static inline NikonGfxTexel nikon_gfx_texel(double s, unsigned size, bool filter)
{
    if (!filter) {
        return (NikonGfxTexel){ (unsigned)s, (unsigned)s, 0 };
    }
    int i = floor(s - 0.5);
    return (NikonGfxTexel){ CLAMP(i, 0, (int)size - 1), CLAMP(i + 1, 0, (int)size - 1), s - 0.5 - i };
}

/* Functional bilinear sampling at texel centers, edge clamping and
 * premultiplied interpolation. Native quality selects 4b7=1; the specific
 * kernel, precision and placement before the color LUTs remain model choices,
 * not measured GV380T behavior. Four equal texels, or a sample exactly on a
 * texel center, give that texel: the weights sum to 1 within 1e-15 and the
 * result is rounded to an integer. */
static inline uint32_t nikon_gfx_fetch(const Z9ImageInput *in, const uint8_t *row0,
                                       const uint8_t *row1, NikonGfxTexel x, double fy)
{
    uint8_t out[4];
    uint32_t value;
    if (in->a8) {
        unsigned p[4] = { row0[x.a], row0[x.b], row1[x.a], row1[x.b] };
        out[0] = out[1] = out[2] = 255;
        if (!in->filter || (!x.f && !fy) || (p[0] == p[1] && p[0] == p[2] && p[0] == p[3])) {
            out[3] = p[0];
        } else {
            double alpha = 0;
            for (unsigned i = 0; i < 4; i++) {
                double weight = (i & 1 ? x.f : 1 - x.f) * (i >> 1 ? fy : 1 - fy);
                double a = p[i] * weight;
                alpha += a;
            }
            out[3] = CLAMP((int)floor(alpha + 0.5), 0, 255);
        }
        memcpy(&value, out, 4);
        return value;
    }
    value = gfx_load32(row0 + x.a * 4);
    if (!in->filter) {
        return value;
    }
    const uint8_t *q[4] = { row0 + x.a * 4, row0 + x.b * 4, row1 + x.a * 4, row1 + x.b * 4 };
    if ((!x.f && !fy) || (value == gfx_load32(q[1]) && value == gfx_load32(q[2]) &&
                          value == gfx_load32(q[3]))) {
        return q[0][3] ? value : 0;
    }
    if (!(q[0][3] | q[1][3] | q[2][3] | q[3][3])) {
        return 0;
    }
    double alpha = 0, rgb[3] = {0};
    for (unsigned i = 0; i < 4; i++) {
        double weight = (i & 1 ? x.f : 1 - x.f) * (i >> 1 ? fy : 1 - fy);
        double a = q[i][3] * weight;
        alpha += a;
        for (unsigned c = 0; c < 3; c++) {
            rgb[c] += q[i][c] * a;
        }
    }
    out[3] = CLAMP((int)floor(alpha + 0.5), 0, 255);
    for (unsigned c = 0; c < 3; c++) {
        out[c] = alpha ? CLAMP((int)floor(rgb[c] / alpha + 0.5), 0, 255) : 0;
    }
    memcpy(&value, out, 4);
    return value;
}

static inline uint32_t nikon_gfx_shade(NikonGfxColor *color, const Z9ImageInput *in, uint32_t rgba)
{
    if (!in->stencil) {
        return nikon_gfx_color(color, rgba);
    }
    uint8_t out[4], alpha[4];
    memcpy(alpha, &rgba, 4);
    memcpy(out, in->paint, 4);
    out[3] = (alpha[3] * in->paint[3] + 127) / 255;
    memcpy(&rgba, out, 4);
    return rgba;
}

/* Rows of shaded samples for the clip x0..x1. Images without rotation reuse
 * one column table: position depends on x or on y alone. */
typedef struct NikonGfxImage {
    const Z9ImageInput *in;
    NikonGfxColor *color;
    unsigned x0, x1;
    bool aligned;
    unsigned begin, end;                /* covered columns of an aligned image */
    NikonGfxTexel *columns;
    uint32_t *samples;                  /* indexed by x - x0 */
} NikonGfxImage;

static bool nikon_gfx_image_init(NikonGfxImage *g, const Z9ImageInput *in, NikonGfxColor *color,
                                 unsigned x0, unsigned x1)
{
    unsigned n = x1 - x0 + 1;
    *g = (NikonGfxImage){ .in = in, .color = color, .x0 = x0, .x1 = x1,
                          .aligned = in->matrix[1] == 0 && in->matrix[3] == 0 };
    g->columns = g_try_new(NikonGfxTexel, n);
    g->samples = g_try_new(uint32_t, n);
    if (!g->columns || !g->samples) {
        return false;
    }
    if (g->aligned) {
        double sx, sy;
        for (unsigned x = x0; x <= x1; x++) {
            graphics_image_position(in, x, 0, &sx, &sy);
            if (sx >= 0 && sx < in->width) {
                if (!g->end) {
                    g->begin = x;
                }
                g->end = x + 1;
                g->columns[x - x0] = nikon_gfx_texel(sx, in->width, in->filter);
            }
        }
    }
    return true;
}

static void nikon_gfx_image_free(NikonGfxImage *g)
{
    g_free(g->columns);
    g_free(g->samples);
}
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(NikonGfxImage, nikon_gfx_image_free)

/* Q11 coordinate of the secondary scaler, clamped to the source. */
static inline NikonGfxTexel nikon_gfx_secondary_texel(int64_t at, unsigned size, bool filter)
{
    double s = at / 2048.0;
    s = CLAMP(s, 0, size - 0.000001);
    return nikon_gfx_texel(s, size, filter);
}

/* Covered columns of row y, empty when end is 0. An affine image covers one
 * interval per row. */
static void nikon_gfx_image_span(const NikonGfxImage *g, unsigned y, unsigned *begin, unsigned *end)
{
    double sx, sy;
    if (g->aligned) {
        graphics_image_position(g->in, g->x0, y, &sx, &sy);
        bool inside = g->end && sy >= 0 && sy < g->in->height;
        *begin = inside ? g->begin : g->x1 + 1;
        *end = inside ? g->end : 0;
        return;
    }
    *begin = g->x1 + 1;
    *end = 0;
    for (unsigned x = g->x0; x <= g->x1; x++) {
        if (graphics_image_position(g->in, x, y, &sx, &sy)) {
            *begin = MIN(*begin, x);
            *end = x + 1;
        }
    }
}

/* One output row of an orthogonal transform. columns belong to x; transposed
 * means that x walks the source rows and y the source columns. */
static void nikon_gfx_sample_row(const Z9ImageInput *in, NikonGfxColor *color,
                                 const NikonGfxTexel *columns, NikonGfxTexel row,
                                 bool transposed, unsigned count, uint32_t *samples)
{
    const uint8_t *row0 = in->bytes + (size_t)row.a * in->stride;
    const uint8_t *row1 = in->bytes + (size_t)row.b * in->stride;
    uint32_t last = 0, shaded = 0;
    for (unsigned x = 0; x < count; x++) {
        uint32_t v = transposed ?
            nikon_gfx_fetch(in, in->bytes + (size_t)columns[x].a * in->stride,
                            in->bytes + (size_t)columns[x].b * in->stride, row, columns[x].f) :
            nikon_gfx_fetch(in, row0, row1, columns[x], row.f);
        if (!x || v != last) {
            shaded = nikon_gfx_shade(color, in, v);
            last = v;
        }
        samples[x] = shaded;
    }
}

/* False when no pixel of rows y0..y1 is covered; a rotated image is not looked at. */
static bool nikon_gfx_image_visible(const NikonGfxImage *g, unsigned y0, unsigned y1)
{
    for (unsigned y = y0; g->aligned && y <= y1; y++) {
        unsigned begin, end;
        nikon_gfx_image_span(g, y, &begin, &end);
        if (end) {
            return true;
        }
    }
    return !g->aligned;
}

/* Source rows used by row y of an aligned image. */
static NikonGfxTexel nikon_gfx_image_source_rows(const NikonGfxImage *g, unsigned y)
{
    double sx, sy;
    graphics_image_position(g->in, g->x0, y, &sx, &sy);
    return nikon_gfx_texel(sy, g->in->height, g->in->filter);
}

/* Fills samples for begin..end-1; false when a rotated span has a hole. */
static bool nikon_gfx_image_row(NikonGfxImage *g, unsigned y, unsigned begin, unsigned end)
{
    const Z9ImageInput *in = g->in;
    double sx, sy;
    if (g->aligned) {
        nikon_gfx_sample_row(in, g->color, g->columns + (begin - g->x0),
                             nikon_gfx_image_source_rows(g, y), false,
                             end - begin, g->samples + (begin - g->x0));
        return true;
    }
    for (unsigned x = begin; x < end; x++) {
        if (!graphics_image_position(in, x, y, &sx, &sy)) {
            return false;
        }
        NikonGfxTexel column = nikon_gfx_texel(sx, in->width, in->filter);
        nikon_gfx_sample_row(in, g->color, &column, nikon_gfx_texel(sy, in->height, in->filter),
                             false, 1, g->samples + (x - g->x0));
    }
    return true;
}

/* ---- path coverage ---- */
typedef struct NikonGfxEdge {
    double min_y, max_y, x0, y0, dx, dy;
    double x;                           /* crossing with the current sample row */
    int winding;
} NikonGfxEdge;

static int nikon_gfx_edge_compare(const void *a, const void *b)
{
    double x = ((const NikonGfxEdge *)a)->min_y, y = ((const NikonGfxEdge *)b)->min_y;
    return (x > y) - (x < y);
}

/* Moves the active list to sample row cy and leaves it ordered by crossing.
 * The list keeps the order of the previous row, so the insertion pass has
 * little to do. The order of equal crossings is free: they enclose no sample
 * and the winding after the last of them is the same. */
static unsigned nikon_gfx_edges_cross(NikonGfxEdge *active, unsigned count,
                                      const NikonGfxEdge *starts, unsigned start_count,
                                      unsigned *next_start, double cy)
{
    unsigned kept = 0;
    for (unsigned i = 0; i < count; i++) {
        if (cy < active[i].max_y) {
            if (kept != i) {
                active[kept] = active[i];
            }
            kept++;
        }
    }
    while (*next_start < start_count && starts[*next_start].min_y <= cy) {
        const NikonGfxEdge *edge = &starts[(*next_start)++];
        if (cy < edge->max_y) {
            active[kept++] = *edge;
        }
    }
    for (unsigned i = 0; i < kept; i++) {
        NikonGfxEdge *e = &active[i];
        e->x = e->x0 + (cy - e->y0) * e->dx / e->dy;
        if (i && active[i - 1].x > e->x) {
            NikonGfxEdge v = *e;
            unsigned j = i;
            do {
                active[j] = active[j - 1];
            } while (--j && active[j - 1].x > v.x);
            active[j] = v;
        }
    }
    return kept;
}

/* Adds the horizontal subsamples begin..end-1 to their pixels. */
static inline void nikon_gfx_cover(uint8_t *coverage, unsigned begin, unsigned end, unsigned axis)
{
    unsigned first = begin / axis, last = end / axis;
    if (first == last) {
        coverage[first] += end - begin;
        return;
    }
    coverage[first] += (first + 1) * axis - begin;
    for (unsigned x = first + 1; x < last; x++) {
        coverage[x] += axis;
    }
    if (end > last * axis) {
        coverage[last] += end - last * axis;
    }
}

/* ---- blending ---- */
static inline void graphics_image_blend(const uint8_t *a, uint8_t *b, bool over)
{
    if (!over || a[3] == 255) {
        memcpy(b, a, 4);
    } else if (!a[3]) {
        if (!b[3]) {
            memset(b, 0, 3);
        }
    } else {
        unsigned alpha = a[3] * 255 + b[3] * (255 - a[3]);
        for (unsigned c = 0; c < 3; c++) {
            unsigned v = a[c] * a[3] * 255 + b[c] * b[3] * (255 - a[3]);
            b[c] = (v + alpha / 2) / alpha;
        }
        b[3] = (alpha + 127) / 255;
    }
}

static void nikon_gfx_blend_row(const uint32_t *samples, uint8_t *target, unsigned count, bool over)
{
    if (!over) {
        memcpy(target, samples, (size_t)count * 4);
        return;
    }
    for (unsigned x = 0; x < count; x++) {
        graphics_image_blend((const uint8_t *)&samples[x], target + x * 4, true);
    }
}

/* ---- 4:2:2 conversion ---- */
typedef struct NikonGfxYuv {
    int forward[9], inverse[9];
} NikonGfxYuv;

static void nikon_gfx_yuv_init(NikonGfxYuv *m, const uint32_t *forward, const uint32_t *inverse)
{
    for (unsigned i = 0; i < 9; i++) {
        m->forward[i] = nikon_gfx_signed(forward[i], 0, 11);
        m->inverse[i] = nikon_gfx_signed(inverse[i], 0, 11);
    }
}

static inline int graphics_yuv_round(int value, unsigned shift)
{
    return (value >> shift) + ((value >> (shift - 1)) & 1);
}

static inline void graphics_yuv_encode(const NikonGfxYuv *m, const uint8_t rgba[2][4], uint8_t *out)
{
    /* CPU 40250718's integer specialization for control=4e4e0002:
     * Y0,Y1,U,V with the first pixel's chroma. Applying CPU arithmetic
     * to the GPU output is a functional contract, not silicon precision. */
    const int *f = m->forward;
#define ROW(p, r) (((f[3 * (r)] * rgba[p][0]) >> 6) + ((f[3 * (r) + 1] * rgba[p][1]) >> 6) + \
                   ((f[3 * (r) + 2] * rgba[p][2]) >> 6))
    int y0 = graphics_yuv_round(ROW(0, 0), 4), y1 = graphics_yuv_round(ROW(1, 0), 4);
    int u = graphics_yuv_round(ROW(0, 1), 4) + 128, v = graphics_yuv_round(ROW(0, 2), 4) + 128;
#undef ROW
    out[0] = CLAMP(y0, 0, 255);
    out[1] = CLAMP(y1, 0, 255);
    out[2] = CLAMP(u, 0, 255);
    out[3] = CLAMP(v, 0, 255);
}

static inline void graphics_yuv_decode(const NikonGfxYuv *m, const uint8_t *packed,
                                       const uint8_t *alpha, uint8_t rgba[2][4])
{
    int u = packed[2] - 128, v = packed[3] - 128;
    for (unsigned row = 0; row < 3; row++) {
        const int *c = m->inverse + 3 * row;
        int chroma = ((c[1] * u) >> 6) + ((c[2] * v) >> 6);
        int a = graphics_yuv_round(((c[0] * packed[0]) >> 6) + chroma, 2);
        int b = graphics_yuv_round(((c[0] * packed[1]) >> 6) + chroma, 2);
        rgba[0][row] = CLAMP(a, 0, 255);
        rgba[1][row] = CLAMP(b, 0, 255);
    }
    rgba[0][3] = alpha[0];
    rgba[1][3] = alpha[1];
}

/* Results of whole pixel pairs. UI layers repeat few pairs, and a transparent
 * source over a constant background is one pair for most of the surface. */
typedef struct NikonGfxPairMemo {
    struct {
        uint64_t samples;
        uint32_t color, out;
        uint16_t alpha, out_alpha;
        uint32_t valid;
    } slot[256];
} NikonGfxPairMemo;

/* One row of an image over YYUV + alpha (planar false) or Y + interleaved UV
 * (planar true: alphas is the UV plane). colors/alphas point at the even column
 * base, samples at column x0. */
static inline void nikon_gfx_yuva_row(const NikonGfxYuv *m, NikonGfxPairMemo *memo,
                               const uint32_t *samples, unsigned x0,
                               unsigned begin, unsigned end, bool over, bool planar,
                               unsigned base, uint8_t *colors, uint8_t *alphas)
{
    unsigned color_bpp = planar ? 1 : 2;
    for (unsigned x = begin & ~1U; x < end; x += 2) {
        uint8_t *pair = colors + (x - base) * color_bpp;
        uint8_t *aa = alphas + (x - base);  /* format71: UV, not alpha */
        uint8_t rgba[2][4] = {{0}}, packed[4], out_alpha[2] = {0};
        bool first = x >= begin, second = x + 1 < end;
        if (first && second) {
            uint64_t s;
            uint32_t color = 0;
            uint16_t alpha = 0;
            memcpy(&s, samples + (x - x0), 8);
            const uint8_t *sb = (const uint8_t *)&samples[x - x0];
            bool opaque = !over || (sb[3] == 255 && sb[7] == 255);
            if (!opaque) {
                uint8_t bytes[4] = { pair[0], pair[1], planar ? aa[0] : pair[2],
                                     planar ? aa[1] : pair[3] };
                memcpy(&color, bytes, 4);
                if (!planar) {
                    memcpy(&alpha, aa, 2);
                }
            }
            uint64_t h = (s ^ color ^ ((uint64_t)alpha << 40)) * UINT64_C(0x9e3779b97f4a7c15);
            __auto_type e = &memo->slot[h >> 56];
            if (!e->valid || e->samples != s || e->color != color || e->alpha != alpha) {
                if (opaque) {
                    memcpy(rgba, &s, 8);
                } else {
                    static const uint8_t full[2] = {255, 255};
                    uint8_t yyuv[4];
                    memcpy(yyuv, &color, 4);
                    graphics_yuv_decode(m, yyuv, planar ? full : (const uint8_t *)&alpha, rgba);
                    graphics_image_blend(sb, rgba[0], true);
                    graphics_image_blend(sb + 4, rgba[1], true);
                }
                graphics_yuv_encode(m, rgba, packed);
                out_alpha[0] = rgba[0][3];
                out_alpha[1] = rgba[1][3];
                e->samples = s;
                e->color = color;
                e->alpha = alpha;
                e->valid = 1;
                memcpy(&e->out, packed, 4);
                memcpy(&e->out_alpha, out_alpha, 2);
            }
            memcpy(packed, &e->out, 4);
            memcpy(out_alpha, &e->out_alpha, 2);
        } else {
            if (over) {
                static const uint8_t full[2] = {255, 255};
                uint8_t yyuv[4] = { pair[0], pair[1], planar ? aa[0] : pair[2],
                                    planar ? aa[1] : pair[3] };
                graphics_yuv_decode(m, yyuv, planar ? full : aa, rgba);
            }
            unsigned p = first ? 0 : 1;
            graphics_image_blend((const uint8_t *)&samples[x + p - x0], rgba[p], over);
            graphics_yuv_encode(m, rgba, packed);
            out_alpha[p] = rgba[p][3];
        }
        /* Odd clips preserve untouched luma/alpha. Chroma is shared: only the
         * even (first) pixel owns U/V for this control word. */
        if (first) {
            pair[0] = packed[0];
            if (planar) {
                aa[0] = packed[2];
                aa[1] = packed[3];
            } else {
                pair[2] = packed[2];
                pair[3] = packed[3];
                aa[0] = out_alpha[0];
            }
        }
        if (second) {
            pair[1] = packed[1];
            if (!planar) {
                aa[1] = out_alpha[1];
            }
        }
    }
}

/* ---- memory of large draws ----
 * The UI redraws whole layers for every LCD frame although few rows change.
 * One slot per layer keeps the source rows, the target rows before the draw
 * and the result. A row is taken from the slot only when every byte it depends
 * on compares equal, whichever target buffer it goes to. */
#define NIKON_GFX_DRAW_SLOTS 12
#ifndef NIKON_GFX_DRAW_PIXELS
#define NIKON_GFX_DRAW_PIXELS 32768     /* smaller draws are cheaper to repeat */
#endif
#define NIKON_GFX_DRAW_BYTES (24u << 20)

typedef struct NikonGfxDrawKey {
    uint64_t source;                    /* tells layers of equal geometry apart */
    double matrix[9];
    unsigned width, height, x0, y0, x1, y1, begin, end;
    unsigned a8, stencil, filter, over, format;
    uint8_t paint[4];
    uint32_t color[10];                 /* control and matrix */
    NikonGfxYuv yuv;
    uint32_t tables[6][256];
} NikonGfxDrawKey;

typedef struct NikonGfxDrawSlot {
    NikonGfxDrawKey key;
    uint8_t *source, *before, *after, *source_same, *row_ok;
    size_t bytes;
    uint64_t used;
} NikonGfxDrawSlot;

typedef struct NikonGfxDraws {
    bool off;
    uint64_t clock, rows_reused, rows_drawn;
    NikonGfxDrawSlot slot[NIKON_GFX_DRAW_SLOTS];
} NikonGfxDraws;

static void nikon_gfx_draws_free(NikonGfxDraws *d)
{
    for (unsigned i = 0; i < NIKON_GFX_DRAW_SLOTS; i++) {
        g_free(d->slot[i].source);      /* one allocation */
        memset(&d->slot[i], 0, sizeof(d->slot[i]));
    }
}

/* Slot of this draw with source_same filled in, or NULL. span is the number of
 * target bytes per row in both planes together. */
static NikonGfxDrawSlot *nikon_gfx_draw_slot(NikonGfxDraws *d, const NikonGfxDrawKey *key,
                                             const Z9ImageInput *in, size_t span)
{
    unsigned rows = key->y1 - key->y0 + 1;
    size_t line = (size_t)in->width * (in->a8 ? 1 : 4);
    size_t bytes = line * in->height + 2 * span * rows + in->height + rows;
    if (d->off || (uint64_t)(key->end - key->begin) * rows < NIKON_GFX_DRAW_PIXELS ||
        bytes > NIKON_GFX_DRAW_BYTES) {
        return NULL;
    }
    NikonGfxDrawSlot *slot = NULL, *oldest = &d->slot[0];
    for (unsigned i = 0; i < NIKON_GFX_DRAW_SLOTS && !slot; i++) {
        if (d->slot[i].source && !memcmp(&d->slot[i].key, key, sizeof(*key))) {
            slot = &d->slot[i];
        } else if (d->slot[i].used < oldest->used) {
            oldest = &d->slot[i];
        }
    }
    bool known = slot != NULL;
    if (!known) {
        slot = oldest;
        if (slot->bytes != bytes) {
            g_free(slot->source);
            slot->bytes = 0;
            slot->source = g_try_malloc(bytes);
            if (!slot->source) {
                return NULL;
            }
            slot->bytes = bytes;
        }
        slot->before = slot->source + line * in->height;
        slot->after = slot->before + span * rows;
        slot->source_same = slot->after + span * rows;
        slot->row_ok = slot->source_same + in->height;
        memset(slot->row_ok, 0, rows);
        slot->key = *key;
    }
    slot->used = ++d->clock;
    for (unsigned y = 0; y < in->height; y++) {
        const uint8_t *now = in->bytes + (size_t)y * in->stride;
        uint8_t *seen = slot->source + line * y;
        slot->source_same[y] = known && !memcmp(seen, now, line);
        if (!slot->source_same[y]) {
            memcpy(seen, now, line);
        }
    }
    return slot;
}

/* Exchanges one row with the slot. planes/bytes describe the row in the work
 * buffers. True: the result was copied there. False: draw it, then keep it. */
static bool nikon_gfx_draw_reuse(NikonGfxDraws *d, NikonGfxDrawSlot *slot, const Z9ImageInput *in,
                                 unsigned index, NikonGfxTexel rows, size_t span,
                                 uint8_t *const planes[2], const size_t bytes[2], bool reads_target)
{
    uint8_t *before = slot->before + span * index, *after = slot->after + span * index;
    bool same = slot->row_ok[index] && slot->source_same[rows.a] && slot->source_same[rows.b];
    if (reads_target) {
        same = same && !memcmp(before, planes[0], bytes[0]) &&
               !memcmp(before + bytes[0], planes[1], bytes[1]);
        if (!same) {
            memcpy(before, planes[0], bytes[0]);
            memcpy(before + bytes[0], planes[1], bytes[1]);
        }
    }
    if (same) {
        memcpy(planes[0], after, bytes[0]);
        memcpy(planes[1], after + bytes[0], bytes[1]);
        d->rows_reused++;
    } else {
        slot->row_ok[index] = 0;
        d->rows_drawn++;
    }
    return same;
}

static void nikon_gfx_draw_keep(NikonGfxDrawSlot *slot, unsigned index, size_t span,
                                uint8_t *const planes[2], const size_t bytes[2])
{
    uint8_t *after = slot->after + span * index;
    memcpy(after, planes[0], bytes[0]);
    memcpy(after + bytes[0], planes[1], bytes[1]);
    slot->row_ok[index] = 1;
}
#endif
