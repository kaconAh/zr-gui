/* SPDX-License-Identifier: GPL-2.0-or-later */
/* P-11. Exercise the real 1542 playback transfer against private guest RAM.
 * The following movie slot is valid writable RAM: ASan alone cannot detect
 * a transfer that accidentally extends into its Y plane. */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MiB (1024u * 1024u)
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define G_N_ELEMENTS(a) (sizeof(a) / sizeof((a)[0]))
#define CLAMP(x, l, h) ((x) < (l) ? (l) : MIN(x, h))
static unsigned lduw_le_p(const uint8_t *p) { return p[0] | p[1] << 8; }
#include "../qemu/nikon-preview-lut.h"
#include "../qemu/nikon-timing-model.h"
#define BASE UINT64_C(0x800000000)
#define OUT (BASE + 16 * MiB)
enum { W = 1280, H = 720, Y = W * H, SLOT = 0x151800, CANARY = 0xa5 };
_Static_assert(SLOT == Y + Y / 2, "B4 movie slot");
static uint8_t ram[20 * MiB];
static size_t written;
static unsigned irqs;

typedef struct {
    WlRawHistory preview_history;
    NikonTimingModel timing_model;
    uint32_t engine1542_config[22][24], engine1542_pending[22];
    unsigned engine1542_playback_histograms, engine1542_playback_jobs, raw_histogram_planes;
    unsigned scan_period_ns;
    bool scan_period_fixed;
    int64_t playback_movie_ns;
    uint64_t playback_movie_jobs;
    bool engine1542_playback_disabled, engine1543_active[2], capture_nv16_requested;
} NikonZ9State;

enum { QEMU_CLOCK_VIRTUAL };
static int64_t now = 1000;
static int64_t qemu_clock_get_ns(int clock) { (void)clock; return now; }

static void release(uint8_t **p) { free(*p); }
#define g_autofree __attribute__((cleanup(release)))
#define g_malloc malloc
enum { MEMTX_OK, MEMTXATTRS_UNSPECIFIED };
static int address_space_memory;

static bool dma_ram_range(NikonZ9State *s, uint64_t p, uint64_t n)
{
    (void)s;
    return n <= sizeof ram && p >= BASE && p - BASE <= sizeof ram - n;
}

static int address_space_read(int *space, uint64_t p, int attrs, uint8_t *dst, size_t n)
{
    assert(space == &address_space_memory && attrs == MEMTXATTRS_UNSPECIFIED);
    assert(dma_ram_range(NULL, p, n) && p + n <= OUT);
    memcpy(dst, ram + (p - BASE), n);
    return MEMTX_OK;
}

static void address_space_write(int *space, uint64_t p, int attrs, const uint8_t *src, size_t n)
{
    assert(space == &address_space_memory && attrs == MEMTXATTRS_UNSPECIFIED);
    assert(dma_ram_range(NULL, p, n) && p >= OUT);
    memcpy(ram + (p - BASE), src, n);
    written += n;
}

static void raw_pipeline_irq_update(NikonZ9State *s)
{
    assert(s->engine1542_pending[1] == 0x11);
    irqs++;
}
#define raw_histogram_image(...) abort() /* Histogram engine disabled. */

/* Address and fixed-point coordinate convention of nikon-z9-capture-nv16.h. */
static uint64_t capture_nv16_address(const uint32_t *c, unsigned offset)
{
    return c[offset / 4] | ((uint64_t)(c[offset / 4 + 1] & 15) << 32);
}

static unsigned capture_nv16_coordinate(const uint32_t *f, unsigned x, bool vertical)
{
    uint64_t phase = f[vertical ? 3 : 2], scale = f[vertical ? 5 : 4];
    return ((phase + x * scale) << f[8]) >> 14;
}

/* Their effect is tested in test_preview_writers.c. */
enum { SHOWN_BY_LV1 };
#define dsp_pass_advance(s) ((void)(s))
#define shown_picture_write(...) ((void)0)
#include "../qemu/nikon-expeed-playback-resize.h"

static void planes(uint32_t *cfg, uint64_t start, unsigned width, unsigned height)
{
    uint64_t uv = start + width * height;
    cfg[8] = (uint32_t)start;
    cfg[9] = start >> 32;
    cfg[10] = (uint32_t)uv;
    cfg[11] = uv >> 32;
    cfg[14] = cfg[15] = width;
}

static void check(unsigned width, unsigned height, bool nv12, unsigned f4,
                  unsigned b4, unsigned uv_rows)
{
    NikonZ9State s = {.scan_period_ns = 33333333};
    assert(playback_scan_period(&s) == 33333333);
    uint32_t *a = s.engine1542_config[1], *b = s.engine1542_config[7];
    uint32_t *f = s.engine1542_config[19];
    a[3] = nv12 ? 0x31000010 : 0x71000010;
    a[19] = f[6] = width;
    a[20] = f[7] = height;
    planes(a, BASE, width, height);
    b[3] = b4;
    planes(b, OUT, W, H);
    f[0] = f4;
    f[4] = width * 0x4000 / W;
    f[5] = height * 0x4000 / H;
    f[11] = W;
    f[12] = H;
    unsigned src_y = width * height, in_sub = nv12 ? 2 : 1;
    uint8_t *dst = ram + (OUT - BASE);
    for (unsigned i = 0; i < src_y + src_y / in_sub; i++) {
        ram[i] = (uint8_t)((i % width) * 7 + (i / width) * 13);
    }
    memset(dst, CANARY, SLOT + Y);
    written = irqs = 0;
    /* A previous live frame, a chroma-only alias and the next slot. */
    WlRawHistory *hist = &s.preview_history;
    hist->enabled = true;
    preview_publish(hist, OUT, OUT + Y, W, H, W);
    preview_publish(hist, BASE, OUT + Y + W * uv_rows - 2, 2, 2, 2);
    preview_publish(hist, OUT + Y + W * uv_rows, OUT + Y + W * uv_rows + Y, W, H, W);
    assert(playback_resize_transfer(&s, 0x1001)); /* A1 -> B4 only */
    assert(!hist->writes[0].id && !hist->writes[1].id && hist->writes[2].id == 3);
    assert(hist->serial == 3); /* PLAY must not publish a new LUT candidate. */
    assert(irqs == 1 && s.engine1542_playback_jobs == 1);
    assert(s.engine1542_config[1][1] == 0x1001);
    /* The LCD must read a slot before the next picture tick of a 59.94p clip. */
    bool movie = nv12 && f4 == 2 && b4 == 0x11000000;
    assert(playback_scan_period(&s) == (movie ? 16666667u : 33333333u));
    now += 200 * 1000000; /* the camera fills its ring first, then pauses */
    assert(playback_scan_period(&s) == (movie ? 16666667u : 33333333u));
    s.scan_period_fixed = true;
    assert(playback_scan_period(&s) == 33333333);
    s.scan_period_fixed = false;
    now += 400 * 1000000; /* stopped or paused */
    assert(playback_scan_period(&s) == 33333333);
    if (uv_rows == H / 2) {
        size_t changed = 0;
        for (unsigned i = 0; i < Y; i++) {
            changed += dst[SLOT + i] != CANARY;
        }
        if (changed) {
            fprintf(stderr, "P-11: %zu bytes changed in adjacent Y at +0x151800\n", changed);
            exit(EXIT_FAILURE);
        }
    }
    assert(written == Y + W * uv_rows);
    for (unsigned r = 0; r < H; r++) {
        unsigned sy = r * height / H;
        for (unsigned x = 0; x < W; x++) {
            assert(dst[r * W + x] == ram[sy * width + x * width / W]);
        }
    }
    for (unsigned r = 0; r < uv_rows; r++) {
        unsigned sy = r * height / uv_rows / in_sub;
        for (unsigned x = 0; x < W; x += 2) {
            unsigned sx = (x * width / W) & ~1u;
            assert(!memcmp(dst + Y + r * W + x, ram + src_y + sy * width + sx, 2));
        }
    }
    if (nv12 && f4 == 0) {
        /* UV pitch differs from Y. Preserve data fully within row padding,
         * invalidate the very last written chroma pair, even on a seek. */
        b[15] = W + 64;
        uint64_t uv = OUT + Y;
        uint64_t tail = uv + (uint64_t)(uv_rows - 1) * b[15] + W;
        preview_publish(hist, uv + W, uv + W + 4, 2, 2, 2);
        preview_publish(hist, tail - 2, BASE, 2, 2, 2);
        s.engine1542_pending[1] = 0;
        assert(playback_resize_transfer(&s, 0x1001));
        assert(hist->writes[3].id == 4 && !hist->writes[4].id);
        assert(!hist->writes[2].id && hist->serial == 5);
    }
}

int main(void)
{
    check(3840, 2160, true, 2, 0x11000000, H / 2);  /* movie ring */
    check(1920, 1080, false, 2, 0x11000000, H);     /* NV16 photo */
    check(3840, 2160, true, 0, 0x11000000, H / 2);  /* generic NV12 */
    check(3840, 2160, true, 2, 0x71000010, H);      /* other B4 descriptor */
    puts("P-11 playback resize PASS");
    return 0;
}
