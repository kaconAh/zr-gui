/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <glib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <assert.h>
#define MiB (1024 * 1024)
static uint16_t lduw_le_p(const void *p) {
    const uint8_t *b = p;
    return b[0] | ((uint16_t)b[1] << 8);
}
static void stw_le_p(void *p, uint16_t v) {
    uint8_t *b = p;
    b[0] = v; b[1] = v >> 8;
}
#include "../qemu/nikon-raw-pixels.h"
static void check_ten_bit(void) {
    /* A complete grey ramp is independent of the Bayer interpolation: all
     * four CFA sites have the same value. Check direct sRGB quantization,
     * rather than comparing this implementation with its own tone table. */
    unsigned non_eight_bit = 0;
    for (unsigned value=0; value<=4095; value++) {
        uint8_t raw[8];
        for (unsigned i=0;i<4;i++) { raw[2*i]=value; raw[2*i+1]=value>>8; }
        NikonRawPixels *p=nikon_raw_pixels_new(raw,2,2,0,4095);
        uint8_t rgb[3];
        nikon_raw_pixels_rgb(p, 0, 0, 8, 6, rgb);
        assert(rgb[0] == rgb[1] && rgb[1] == rgb[2]);
        uint16_t *out=nikon_raw_pixels_yuv10(p,8,6);
        assert(out);
        double linear=(double)value/4095;
        double encoded=linear<=0.0031308?12.92*linear:
            1.055*pow(linear,1.0/2.4)-0.055;
        unsigned wanted=lrint(encoded*1023);
        for (unsigned i=0;i<48;i++) { assert(out[i]==wanted); }
        for (unsigned i=48;i<72;i++) { assert(out[i]==512); }
        unsigned eight=lrint(encoded*255);
        non_eight_bit += wanted != (eight*1023+127)/255;
        assert(!nikon_raw_pixels_yuv10(p,7,6));
        assert(!nikon_raw_pixels_yuv10(p,8,0));
        assert(!nikon_raw_pixels_yuv10(p,8194,2));
        g_free(out);nikon_raw_pixels_free(p);
    }
    assert(non_eight_bit>1000);
    assert(!nikon_raw_pixels_yuv10(NULL,8,6));
}
#include "../qemu/nikon-preview-lut.h"
static void check_preview_lut(void)
{
    /* Encode one cube axis into neutral luma. Verify channel order, every
     * interpolation fraction and both extrema, including the last corner. */
    uint8_t grid[WL_LUT_BYTES];
    for (unsigned axis = 0; axis < 3; axis++) {
        for (unsigned i = 0; i < 17*17*17; i++) {
            unsigned sample = i / (axis == 0 ? 1 : axis == 1 ? 17 : 289) % 17;
            unsigned level = MIN(sample * 256, 4095u);
            uint8_t *p = grid + 6*i;
            p[0] = level;
            p[1] = level >> 8;
            p[2] = p[4] = 0;
            p[3] = p[5] = 8;
        }
        for (int i = 0; i < 256; i++) {
            int rgb[] = {i, (147*i) & 255, 255-i};
            int expected = rgb[axis];
            preview_apply(grid, rgb);
            assert(abs(rgb[0] - expected) <= 1);
            assert(rgb[0] == rgb[1] && rgb[1] == rgb[2]);
        }
        int white[] = {255,255,255};
        preview_apply(grid, white);
        assert(white[0] == 255 && white[1] == 255 && white[2] == 255);
    }
    const uint8_t red[] = {0xc7, 4, 0x4c, 5, 0xff, 15};
    for (unsigned i = 0; i < sizeof(grid); i += sizeof(red)) {
        memcpy(grid + i, red, sizeof(red));
    }
    int color[] = {73, 92, 175};
    preview_apply(grid, color);
    assert(color[0] == 255 && color[1] <= 1 && color[2] <= 1);
}

static void check_lut_generation(void) {
    WlRawHistory h = {0};
    WlPreviewLut lut = {.y=100, .uv=200, .width=8, .height=4, .pitch=8};
    preview_publish(&h, 100, 200, 8, 4, 8);
    lut.generation = preview_generation(&h, &lut);
    assert(lut.generation && !preview_valid(&h, &lut, 0, false));
    assert(!preview_valid(&h, &lut, 4, false));
    assert(!preview_valid(&h, &lut, 5, false));
    h.enabled = true;
    assert(preview_valid(&h, &lut, 0, false));
    assert(preview_valid(&h, &lut, 5, false));
    assert(!preview_valid(&h, &lut, 5, true));
    preview_invalidate(&h, 132, 216, 4, 8, 2);
    assert(preview_valid(&h, &lut, 6, false));
    preview_invalidate(&h, 215, 400, 4, 8, 1);
    assert(!preview_valid(&h, &lut, 6, false));
    preview_publish(&h, 100, 200, 8, 4, 8);
    assert(!preview_valid(&h, &lut, 6, false));
    lut.generation = preview_generation(&h, &lut);
    for (unsigned i=0; i<G_N_ELEMENTS(h.writes); i++) {
        preview_publish(&h, 1000+i*64, 1032+i*64, 8, 4, 8);
    }
    assert(!preview_valid(&h, &lut, 7, false));
}

static void check_aspect_roi(void) {
    /* 1800x1200 (3:2) synthetic scene */
    NikonRawPixels p = {.width = 1800, .height = 1200, .white = 16383};
    unsigned rx, ry, rw, rh;

    /* 3:2 Open Gate (6064x4040) -> full 3:2 frame */
    nikon_raw_aspect_roi(&p, 6064, 4040, &rx, &ry, &rw, &rh);
    assert(rx == 0 && ry == 0 && rw == 1800 && rh == 1200);

    /* 16:9 Wide REC (6060x3410) -> vertical center crop, even RGGB phase */
    nikon_raw_aspect_roi(&p, 6060, 3410, &rx, &ry, &rw, &rh);
    assert(rx == 0 && rw == 1800);
    assert((ry & 1) == 0 && (rh & 1) == 0);
    assert(rh >= 1010 && rh <= 1016 && ry == ((1200 - rh) / 2 & ~1U));

    /* 16:9 Wide STBY (6064x3432) -> vertical center crop, even RGGB phase */
    nikon_raw_aspect_roi(&p, 6064, 3432, &rx, &ry, &rw, &rh);
    assert(rx == 0 && rw == 1800);
    assert((ry & 1) == 0 && (rh & 1) == 0);
    assert(rh >= 1016 && rh <= 1020 && ry == ((1200 - rh) / 2 & ~1U));

    /* Line-skipped extreme aspect (6064x1140) -> fallback to full frame */
    nikon_raw_aspect_roi(&p, 6064, 1140, &rx, &ry, &rw, &rh);
    assert(rx == 0 && ry == 0 && rw == 1800 && rh == 1200);

    /* 16:9 scene (1920x1080) into 3:2 Open Gate -> horizontal center crop */
    NikonRawPixels p16 = {.width = 1920, .height = 1080, .white = 16383};
    nikon_raw_aspect_roi(&p16, 6064, 4040, &rx, &ry, &rw, &rh);
    assert(ry == 0 && rh == 1080);
    assert((rx & 1) == 0 && (rw & 1) == 0);
    assert(rw >= 1618 && rw <= 1624 && rx == ((1920 - rw) / 2 & ~1U));

    /* Verify nikon_raw_pixels_yuv_roi samples only inside the requested ROI:
     * 4x4 Bayer: top 2 rows white, bottom 2 rows black. Cropping bottom 2 rows
     * must yield black (Y==0), cropping top 2 rows must yield white (Y==255). */
    uint8_t bayer4x4[4 * 4 * 2] = {0};
    for (unsigned i = 0; i < 4 * 2; i++) {
        bayer4x4[i * 2] = 0xff;
        bayer4x4[i * 2 + 1] = 0x0f;
    }
    NikonRawPixels *q = nikon_raw_pixels_new(bayer4x4, 4, 4, 0, 4095);
    assert(q);
    uint8_t *top = nikon_raw_pixels_yuv_roi(q, 0, 0, 4, 2, 4, 2, 4, true);
    uint8_t *bot = nikon_raw_pixels_yuv_roi(q, 0, 2, 4, 2, 4, 2, 4, true);
    assert(top && bot);
    for (unsigned i = 0; i < 8; i++) {
        assert(top[i] == 255);
        assert(bot[i] == 0);
    }
    assert(!nikon_raw_pixels_yuv_roi(q, 1, 0, 2, 2, 4, 2, 4, true)); /* odd roi_x rejected */
    assert(!nikon_raw_pixels_yuv_roi(q, 0, 0, 6, 2, 4, 2, 4, true)); /* OOB roi_w rejected */
    uint16_t *top10 = nikon_raw_pixels_yuv10_roi(q, 0, 0, 4, 2, 4, 2);
    uint16_t *bot10 = nikon_raw_pixels_yuv10_roi(q, 0, 2, 4, 2, 4, 2);
    assert(top10 && bot10);
    for (unsigned i = 0; i < 8; i++) {
        assert(top10[i] == 1023);
        assert(bot10[i] == 0);
    }
    assert(!nikon_raw_pixels_yuv10_roi(q, 1, 0, 2, 2, 4, 2));
    /* Line-skipped 6064x1140 carrying 1800x1200 (3:2) into 1280x720 (16:9) -> vertical crop */
    NikonRawPixels ls = {.width = 6064, .height = 1140, .white = 16383};
    nikon_raw_f_roi(NULL, &ls, &p, 1280, 720, &rx, &ry, &rw, &rh);
    assert(rx == 0 && rw == 6064 && (ry & 1) == 0 && (rh & 1) == 0 && rh >= 960 && rh <= 964);
    g_free(top10);
    g_free(bot10);
    g_free(top);
    g_free(bot);
    nikon_raw_pixels_free(q);
}

/* The row pool gives the bytes of a plain loop, for every split and also when many
 * jobs follow each other faster than the helpers wake up. */
static void count_rows(void *opaque, unsigned begin, unsigned end)
{
    int *seen = opaque;
    for (unsigned y = begin; y < end; y++) { g_atomic_int_inc(&seen[y]); }
}
#ifdef __APPLE__
static void slow_row(void *opaque, unsigned begin, unsigned end)
{
    int *seen = opaque;
    if (qos_class_self() != QOS_CLASS_USER_INITIATED) { g_atomic_int_inc(&seen[0]); }
    g_atomic_int_add(&seen[1], end - begin);
    g_usleep(2000);
}
static gpointer check_priority(gpointer unused)
{
    int seen[2] = {0, 0};
    (void)unused;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    gint64 t = g_get_monotonic_time();
    nikon_rows_run(slow_row, seen, 40, 1);
    assert(seen[0] == 0 && seen[1] == 40);
    assert(g_get_monotonic_time() - t >= 40 * 2000 / (1 + NIKON_HOST_ROWS_HELPERS));
    return NULL;
}
#endif
static void check_rows(void)
{
#ifdef __APPLE__
    g_thread_join(g_thread_new("priority", check_priority, NULL));
#endif
    static const unsigned total[] = {1, 2, 31, 32, 33, 97, 1080};
    static int seen[1080];
    for (unsigned n = 0; n < 7000; n++) {
        unsigned rows = total[n % G_N_ELEMENTS(total)];
        memset(seen, 0, sizeof(seen));
        nikon_rows_run(count_rows, seen, rows, n % 3 ? 32 : 1);
        for (unsigned y = 0; y < G_N_ELEMENTS(seen); y++) { assert(seen[y] == (y < rows)); }
    }
    enum { SW = 1516, SH = 1010 };
    uint8_t *raw = g_malloc(SW * SH * 2);
    uint32_t v = 1;
    for (unsigned i = 0; i < SW * SH; i++) {
        v = v * 1664525 + 1013904223;
        raw[2 * i] = v >> 16; raw[2 * i + 1] = v >> 28;
    }
    NikonRawPixels *p = nikon_raw_pixels_new(raw, SW, SH, 0, 4095);
    static const struct { unsigned w, h, stride; bool half; } out[] = {
        {1920, 1080, 1920, true}, {1024, 682, 1088, false}, {640, 34, 640, true}, {2560, 1440, 2560, false}};
    for (unsigned n = 0; n < G_N_ELEMENTS(out); n++) {
        unsigned w = out[n].w, h = out[n].h, stride = out[n].stride;
        size_t luma = (size_t)stride * h, bytes = luma + luma / (out[n].half ? 2 : 1);
        g_autofree uint8_t *mvd = nikon_raw_pixels_luma(p, w, h, stride);
        g_autofree uint8_t *nv12 = nikon_raw_pixels_yuv(p, w, h, stride, true);
        assert(mvd && nv12 && !memcmp(mvd, nv12, luma));
        uint8_t *got = nikon_raw_pixels_yuv_roi(p, 4, 2, SW - 8, SH - 4, w, h, stride, out[n].half);
        uint16_t *got10 = nikon_raw_pixels_yuv10_roi(p, 4, 2, SW - 8, SH - 4, w, h);
        uint8_t *want = g_memdup2(got, bytes);
        uint16_t *want10 = g_new0(uint16_t, (size_t)w * h * 3 / 2);
        g_autofree unsigned *sx = g_new(unsigned, w), *sy = g_new(unsigned, h);
        for (unsigned x = 0; x < w; x++) { sx[x] = 4 + MIN((SW - 8) / 2 - 1, (uint64_t)x * ((SW - 8) / 2) / w) * 2; }
        for (unsigned y = 0; y < h; y++) { sy[y] = 2 + MIN((SH - 4) / 2 - 1, (uint64_t)y * ((SH - 4) / 2) / h) * 2; }
        for (unsigned y = 0; y < h; y++) { memset(want + (size_t)y * stride, 0x55, w); }
        for (unsigned y = 0; y < h / (out[n].half ? 2 : 1); y++) { memset(want + luma + (size_t)y * stride, 0x55, w); }
        NikonYuvRows c = { .p = p, .sx_lut = sx, .sy_lut = sy, .data = want, .uv = want + luma,
            .w = w, .stride = stride, .uv_half = out[n].half };
        nikon_yuv_rows(&c, 0, h);
        assert(!memcmp(got, want, bytes));
        c.data = want10; c.uv = want10 + (size_t)w * h;
        nikon_yuv10_rows(&c, 0, h);
        assert(!memcmp(got10, want10, (size_t)w * h * 3));
        g_free(got); g_free(got10); g_free(want); g_free(want10);
    }
    nikon_raw_pixels_free(p);
    g_free(raw);
}
/* The resized cells are those of the plain per-sample formula, for a 12-bit and a 14-bit source. */
static void check_cells14(void)
{
    enum { SW = 316, SH = 210 };
    static uint8_t raw[SW * SH * 2];
    for (unsigned n = 0; n < 3; n++) {
        unsigned white = n == 0 ? 4095 : n == 1 ? 16383 : 65535;
        for (unsigned i = 0; i < SW * SH; i++) { stw_le_p(raw + 2 * i, (i * 2654435761u >> 9) & 65535); }
        NikonRawPixels *from = nikon_raw_pixels_new(raw, SW, SH, 0, white);
        static const unsigned to[][2] = {{640, 360}, {130, 74}, {316, 210}, {2, 2}};
        for (unsigned k = 0; k < G_N_ELEMENTS(to); k++) {
            unsigned w = to[k][0], h = to[k][1], rx = 4, ry = 6, rw = SW - 10, rh = SH - 12;
            NikonRawPixels *p = nikon_raw_pixels_cells14(from, rx, ry, rw, rh, w, h);
            uint8_t *copy = g_malloc((size_t)w * h * 2);
            for (unsigned y = 0; y < h; y++) {
                unsigned sy = ry + (uint64_t)(y / 2) * (rh / 2) / (h / 2) * 2 + (y & 1);
                for (unsigned x = 0; x < w; x++) {
                    unsigned sx = rx + (uint64_t)(x / 2) * (rw / 2) / (w / 2) * 2 + (x & 1);
                    unsigned v = MIN(16383, ((uint64_t)from->samples[sy * SW + sx] * 16383 + white / 2) / white);
                    assert(p->samples[(size_t)y * w + x] == v);
                    stw_le_p(copy + ((size_t)y * w + x) * 2, v);
                }
            }
            NikonRawPixels *q = nikon_raw_pixels_new(copy, w, h, 0, 16383);
            assert(q->white == p->white && !memcmp(q->tone, p->tone, 65536) && !memcmp(q->tone10, p->tone10, 131072));
            nikon_raw_pixels_free(p); nikon_raw_pixels_free(q); g_free(copy);
        }
        nikon_raw_pixels_free(from);
    }
    assert(!nikon_raw_pixels_cells14(NULL, 0, 0, 2, 2, 3, 2));
}
/* Captured IMPRSZ F1 / F3 words during a 6K R3D take. Offsets can
 * exceed the subwindow dimensions, and panning keeps the span fixed. */
static void check_recording_magnifier(void) {
    const uint32_t main_f[] = {0,4,0,0,16384,16384,1920,1080,0,0,0,1920,1080};
    const uint32_t lcd[][13] = {
        {0,1,5898240,2293760,16384,16384,1200,800,0,0,0,1200,800},
        {0,1,10817737,5574853,8178,8171,600,400,0,0,0,1200,800},
        {0,1,13273289,7211205,4082,4075,300,200,0,0,0,1200,800},
        {0,1,13797577,7211205,4082,4075,300,200,0,0,0,1200,800},
        {0,1,13273289,7440119,4082,3502,300,172,0,0,0,1200,800},
        {0,1,4507,4567,25206,25134,1920,1080,0,0,0,1248,704}
    };
    const unsigned expect[][4] = {
        {360,140,1200,800}, {660,340,600,400}, {810,440,300,200},
        {842,440,300,200}, {810,454,300,172}, {0,0,1920,1080}
    };
    NikonRawPixels p = {.width=1920, .height=1080};
    unsigned x,y,w,h;
    for (unsigned i=0; i<G_N_ELEMENTS(lcd); i++) {
        nikon_raw_lv_roi(lcd[i],main_f,&p,&p,lcd[i][11],lcd[i][12],&x,&y,&w,&h);
        assert(x==expect[i][0] && y==expect[i][1] && w==expect[i][2] && h==expect[i][3]);
    }
    nikon_raw_lv_roi(lcd[2],NULL,&p,&p,1200,800,&x,&y,&w,&h);
    assert(!x && !y && w==1920 && h==1080);
    nikon_raw_f_roi(main_f,&p,&p,1920,1080,&x,&y,&w,&h);
    assert(!x && !y && w==1920 && h==1080);
}
int main(void) {
    check_recording_magnifier();
    check_cells14();
    check_rows();
    check_aspect_roi();
    check_lut_generation();
    check_preview_lut();
    check_ten_bit();
    const uint8_t red[8] = {255,15,0,0,0,0,0,0};
    const uint8_t white[8] = {255,15,255,15,255,15,255,15};
    const uint8_t black[8] = {0};
    const uint8_t *inputs[] = {red, white, black};
    const int expected[][3] = {{77,85,255},{255,128,128},{0,128,128}};
    for (unsigned i=0;i<3;i++) {
        NikonRawPixels *p=nikon_raw_pixels_new(inputs[i],2,2,0,4095);
        assert(p);
        for (unsigned half=0;half<2;half++) {
            uint8_t *out=nikon_raw_pixels_yuv(p,8,6,10,half);
            assert(out);
            for (unsigned y=0;y<6;y++) {
                for (unsigned x=0;x<8;x++) assert(abs(out[y*10+x]-expected[i][0])<=1);
                assert(out[y*10+8]==0 && out[y*10+9]==0);
            }
            for (unsigned y=0;y<(half?3:6);y++) {
                for (unsigned x=0;x<8;x+=2) {
                    assert(abs(out[60+y*10+x]-expected[i][1])<=1);
                    assert(abs(out[61+y*10+x]-expected[i][2])<=1);
                }
                assert(out[68+y*10]==128 && out[69+y*10]==128);
            }
            g_free(out);
        }
        assert(!nikon_raw_pixels_luma(NULL,8,6,8));
        assert(!nikon_raw_pixels_luma(p,8,6,6));
        assert(!nikon_raw_pixels_luma(p,7,6,8));
        assert(!nikon_raw_pixels_yuv(p,8,6,6,true));
        assert(!nikon_raw_pixels_yuv(p,7,6,8,true));
        nikon_raw_pixels_free(p);
    }
    assert(!nikon_raw_pixels_new(red,1,2,0,4095));
    assert(!nikon_raw_pixels_new(red,2,2,4095,4095));
    return 0;
}
