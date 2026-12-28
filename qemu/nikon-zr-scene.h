/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Unified synthetic & file-backed RAW Bayer scene generator for Nikon ZR lab.
 * Single source of truth: writes RGGB 14-bit samples into s->raw_pixels and
 * recomputes s->statistics_means[12][30], so LV, proxy, R3D/H.265 recording,
 * 15430100 histogram/RGB planes, and 150d AE all observe the exact same scene.
 *
 * Opt-in via QOM property "zr-scene" (default "fixture" = untouched
 * statistics-raw file, zero overhead on the default regression path).
 */
#ifndef ZR_SCENE_TYPES_DEFINED
#define ZR_SCENE_TYPES_DEFINED

#include <dirent.h>
#include <math.h>
#include "nikon-zr-lutchart.h"

#define ZR_SCENE_MAX_FACES 8
#define ZR_SCENE_SYNTH_W 1200U
#define ZR_SCENE_SYNTH_H 800U

typedef struct ZrSceneFace {
    int x; /* center X in 0..1000 */
    int y; /* center Y in 0..1000 */
    int w; /* width in 0..1000 */
    int h; /* height in 0..1000 */
} ZrSceneFace;

typedef struct ZrSceneState {
    char *spec;
    char *pending_spec;
    bool active;
    bool animated;
    uint64_t epoch;
    uint64_t frames;
    uint64_t last_tick_ns;
    uint32_t rng;
    unsigned face_count;
    ZrSceneFace faces[ZR_SCENE_MAX_FACES];
    /* Expected 8-bit sRGB stats from the last rendered scene frame */
    double rgb_mean[3];
    unsigned rgb_clip_permille[3]; /* pixels >= 250 in per-mille */
    /* Backup of original fixture so switching back to "fixture" is lossless */
    NikonRawPixels *fixture_backup;
    uint16_t fixture_means[12][30];
    unsigned fixture_black;
    unsigned fixture_white;
    /* Sequence playback (seq:<dir>) */
    GPtrArray *seq_paths;
    unsigned seq_index;
} ZrSceneState;

#endif /* ZR_SCENE_TYPES_DEFINED */

#ifdef ZR_SCENE_IMPL
#ifndef ZR_SCENE_IMPL_DEFINED
#define ZR_SCENE_IMPL_DEFINED

static uint16_t zr_scene_srgb_lut[256];
static bool zr_scene_srgb_lut_ready;

static void zr_scene_init_lut(void)
{
    if (zr_scene_srgb_lut_ready) {
        return;
    }
    for (unsigned i = 0; i < 256; i++) {
        double s = (double)i / 255.0;
        double lin = s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
        long v = lrint(lin * 16383.0);
        zr_scene_srgb_lut[i] = (uint16_t)CLAMP(v, 0, 16383);
    }
    zr_scene_srgb_lut_ready = true;
}

static inline uint32_t zr_scene_xorshift32(uint32_t *state)
{
    uint32_t x = *state ? *state : 0x9e3779b9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static inline void zr_scene_set_cell(uint16_t *samples, unsigned w,
                                     unsigned cx, unsigned cy,
                                     uint16_t r, uint16_t g, uint16_t b)
{
    size_t row0 = (size_t)(cy * 2) * w + cx * 2;
    size_t row1 = row0 + w;
    samples[row0] = r;
    samples[row0 + 1] = g;
    samples[row1] = g;
    samples[row1 + 1] = b;
}

static void zr_scene_recompute_stats(NikonZ9State *s)
{
    const NikonRawPixels *p = s->raw_pixels;
    if (!p || !p->samples || p->width < 60 || p->height < 24) {
        return;
    }
    unsigned w = p->width, h = p->height;
    /* Stride by 2x2 Bayer cells when image is very large (>4M px) to stay <2ms */
    unsigned step = ((uint64_t)w * h > 4000000ULL) ? 4 : 2;
    for (unsigned y = 0; y < 12; y++) {
        unsigned y0 = 2 * ((h / 2) * y / 12);
        unsigned y1 = 2 * ((h / 2) * (y + 1) / 12);
        for (unsigned x = 0; x < 30; x++) {
            unsigned x0 = 2 * ((w / 2) * x / 30);
            unsigned x1 = 2 * ((w / 2) * (x + 1) / 30);
            uint64_t sum = 0, count = 0;
            for (unsigned yy = y0; yy + 1 < y1; yy += step) {
                const uint16_t *r0 = p->samples + (size_t)yy * w;
                const uint16_t *r1 = r0 + w;
                for (unsigned xx = x0; xx + 1 < x1; xx += step) {
                    sum += (uint64_t)r0[xx] + r0[xx + 1] + r1[xx] + r1[xx + 1];
                    count += 4;
                }
            }
            s->statistics_means[y][x] = count ? (uint16_t)((sum + count / 2) / count) : 0;
        }
    }
    /* Compute expected 8-bit sRGB mean and clip per-mille (matching tone[]) */
    uint64_t rgb_sum[3] = {0, 0, 0};
    uint64_t rgb_clip[3] = {0, 0, 0};
    uint64_t cells = 0;
    for (unsigned yy = 0; yy + 1 < h; yy += step) {
        const uint16_t *r0 = p->samples + (size_t)yy * w;
        const uint16_t *r1 = r0 + w;
        for (unsigned xx = 0; xx + 1 < w; xx += step) {
            unsigned rv = p->tone[r0[xx]];
            unsigned gv = p->tone[((unsigned)r0[xx + 1] + r1[xx] + 1) / 2];
            unsigned bv = p->tone[r1[xx + 1]];
            rgb_sum[0] += rv; rgb_sum[1] += gv; rgb_sum[2] += bv;
            if (rv >= 250) { rgb_clip[0]++; }
            if (gv >= 250) { rgb_clip[1]++; }
            if (bv >= 250) { rgb_clip[2]++; }
            cells++;
        }
    }
    if (cells) {
        for (unsigned c = 0; c < 3; c++) {
            s->zr_scene.rgb_mean[c] = (double)rgb_sum[c] / (double)cells;
            s->zr_scene.rgb_clip_permille[c] = (unsigned)((rgb_clip[c] * 1000ULL + cells / 2) / cells);
        }
    }
}

static bool zr_scene_ensure_buffer(NikonZ9State *s, unsigned w, unsigned h,
                                   unsigned black, unsigned white)
{
    if (!s->zr_scene.fixture_backup && s->raw_pixels) {
        s->zr_scene.fixture_backup = s->raw_pixels;
        memcpy(s->zr_scene.fixture_means, s->statistics_means, sizeof(s->statistics_means));
        s->zr_scene.fixture_black = s->statistics_black;
        s->zr_scene.fixture_white = s->statistics_white;
        s->raw_pixels = NULL;
    }
    if (s->raw_pixels && s->raw_pixels != s->zr_scene.fixture_backup &&
        s->raw_pixels->width == w && s->raw_pixels->height == h &&
        s->raw_pixels->white == white && s->statistics_black == black) {
        return true;
    }
    if (s->raw_pixels && s->raw_pixels != s->zr_scene.fixture_backup) {
        nikon_raw_pixels_free(s->raw_pixels);
        s->raw_pixels = NULL;
    }
    /* Each accepted source fills every sample before returning. */
    NikonRawPixels *p = nikon_raw_pixels_alloc(w, h, black, white);
    if (!p) {
        return false;
    }
    s->raw_pixels = p;
    s->statistics_black = black;
    s->statistics_white = white;
    return true;
}

static bool zr_scene_load_nz9raw(NikonZ9State *s, const char *path)
{
    g_autofree gchar *raw = NULL;
    gsize size = 0;
    if (!path || !g_file_get_contents(path, &raw, &size, NULL) ||
        size < 32 || memcmp(raw, "NZ9RAW1\0", 8)) {
        return false;
    }
    unsigned w = ldl_le_p(raw + 8), h = ldl_le_p(raw + 12);
    unsigned bits = ldl_le_p(raw + 16), cfa = ldl_le_p(raw + 20);
    unsigned black = ldl_le_p(raw + 24), white = ldl_le_p(raw + 28);
    if (w < 60 || h < 24 || w > NIKON_RAW_MAX_DIMENSION ||
        h > NIKON_RAW_MAX_DIMENSION || ((w | h) & 1) ||
        !bits || bits > 16 || cfa || black >= white || white >= (1U << bits) ||
        (uint64_t)w * h > NIKON_RAW_MAX_SAMPLES || size != 32 + (uint64_t)w * h * 2) {
        return false;
    }
    if (!zr_scene_ensure_buffer(s, w, h, black, white)) {
        return false;
    }
    for (size_t i = 0; i < (size_t)w * h; i++) {
        s->raw_pixels->samples[i] = lduw_le_p(raw + 32 + i * 2);
    }
    return true;
}

static int zr_scene_str_cmp(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

/* A directory without frames leaves the running sequence untouched. */
static bool zr_scene_scan_seq(NikonZ9State *s, const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d) {
        return false;
    }
    GPtrArray *arr = g_ptr_array_new_with_free_func(g_free);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len > 4 && strcmp(ent->d_name + len - 4, ".raw") == 0) {
            g_ptr_array_add(arr, g_build_filename(dir_path, ent->d_name, NULL));
        }
    }
    closedir(d);
    if (!arr->len) {
        g_ptr_array_free(arr, true);
        return false;
    }
    g_ptr_array_sort(arr, zr_scene_str_cmp);
    if (s->zr_scene.seq_paths) {
        g_ptr_array_free(s->zr_scene.seq_paths, true);
    }
    s->zr_scene.seq_index = 0;
    s->zr_scene.seq_paths = arr;
    return true;
}

static void zr_scene_parse_faces(NikonZ9State *s, const char *arg)
{
    s->zr_scene.face_count = 0;
    if (!arg || !*arg || strcmp(arg, "center") == 0) {
        s->zr_scene.faces[0] = (ZrSceneFace){500, 450, 180, 260};
        s->zr_scene.face_count = 1;
        return;
    }
    if (strcmp(arg, "top") == 0) {
        s->zr_scene.faces[0] = (ZrSceneFace){500, 170, 160, 220};
        s->zr_scene.face_count = 1;
        return;
    }
    if (strcmp(arg, "bottom") == 0) {
        s->zr_scene.faces[0] = (ZrSceneFace){500, 830, 160, 220};
        s->zr_scene.face_count = 1;
        return;
    }
    if (strcmp(arg, "all") == 0) {
        s->zr_scene.faces[0] = (ZrSceneFace){500, 170, 150, 200};
        s->zr_scene.faces[1] = (ZrSceneFace){500, 500, 150, 200};
        s->zr_scene.faces[2] = (ZrSceneFace){500, 830, 150, 200};
        s->zr_scene.face_count = 3;
        return;
    }
    g_auto(GStrv) parts = g_strsplit(arg, ";", ZR_SCENE_MAX_FACES);
    for (unsigned i = 0; parts[i] && s->zr_scene.face_count < ZR_SCENE_MAX_FACES; i++) {
        int x = 500, y = 500, w = 160, h = 220;
        if (sscanf(parts[i], "%d,%d,%d,%d", &x, &y, &w, &h) >= 2) {
            s->zr_scene.faces[s->zr_scene.face_count++] = (ZrSceneFace){
                CLAMP(x, 20, 980), CLAMP(y, 20, 980),
                CLAMP(w, 40, 600), CLAMP(h, 40, 600)
            };
        }
    }
    if (!s->zr_scene.face_count) {
        s->zr_scene.faces[0] = (ZrSceneFace){500, 450, 180, 260};
        s->zr_scene.face_count = 1;
    }
}

static bool zr_scene_render(NikonZ9State *s, uint64_t now_ns)
{
    zr_scene_init_lut();
    const char *spec = s->zr_scene.spec;
    if (!spec || !*spec || strcmp(spec, "fixture") == 0) {
        return false;
    }
    if (g_str_has_prefix(spec, "file:")) {
        if (!zr_scene_load_nz9raw(s, spec + 5)) {
            return false;
        }
        zr_scene_recompute_stats(s);
        return true;
    }
    if (g_str_has_prefix(spec, "seq:")) {
        if (!s->zr_scene.seq_paths || !s->zr_scene.seq_paths->len) {
            return false;
        }
        const char *path = g_ptr_array_index(s->zr_scene.seq_paths,
                                             s->zr_scene.seq_index % s->zr_scene.seq_paths->len);
        s->zr_scene.seq_index = (s->zr_scene.seq_index + 1) % s->zr_scene.seq_paths->len;
        if (!zr_scene_load_nz9raw(s, path)) {
            return false;
        }
        zr_scene_recompute_stats(s);
        return true;
    }

    /* An unsupported request must leave the previous scene's buffer intact. */
    if (strcmp(spec, "gray-wedge") && strcmp(spec, "ramp") && strcmp(spec, "color-bars") &&
        !g_str_has_prefix(spec, "clip-") && !g_str_has_prefix(spec, "underexposed") &&
        !g_str_has_prefix(spec, "solid:") && !g_str_has_prefix(spec, "motion") &&
        !g_str_has_prefix(spec, "noise") && !g_str_has_prefix(spec, "flash") &&
        !g_str_has_prefix(spec, "sweep") && !g_str_has_prefix(spec, "faces") &&
        strcmp(spec, "lutchart")) {
        return false;
    }
    unsigned w = ZR_SCENE_SYNTH_W, h = ZR_SCENE_SYNTH_H;
    if (!zr_scene_ensure_buffer(s, w, h, 0, 16383)) {
        return false;
    }
    uint16_t *samples = s->raw_pixels->samples;
    unsigned cw = w / 2, ch = h / 2;

    if (strcmp(spec, "gray-wedge") == 0 || strcmp(spec, "ramp") == 0) {
        for (unsigned cy = 0; cy < ch; cy++) {
            bool top = cy < ch / 2;
            for (unsigned cx = 0; cx < cw; cx++) {
                uint8_t v = top ? (uint8_t)((cx * 16 / cw) * 17)
                                : (uint8_t)(cx * 255 / (cw - 1));
                uint16_t lin = zr_scene_srgb_lut[v];
                zr_scene_set_cell(samples, w, cx, cy, lin, lin, lin);
            }
        }
    } else if (strcmp(spec, "color-bars") == 0) {
        static const uint8_t bars[8][3] = {
            {255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
            {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {0, 0, 0}
        };
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                unsigned b = MIN(7U, cx * 8 / cw);
                zr_scene_set_cell(samples, w, cx, cy,
                                  zr_scene_srgb_lut[bars[b][0]],
                                  zr_scene_srgb_lut[bars[b][1]],
                                  zr_scene_srgb_lut[bars[b][2]]);
            }
        }
    } else if (g_str_has_prefix(spec, "clip-")) {
        const char *mode = spec + 5;
        int pct = 50;
        const char *colon = strchr(mode, ':');
        if (colon) {
            pct = CLAMP(atoi(colon + 1), 1, 100);
        }
        uint8_t cr = 96, cg = 96, cb = 96;
        if (g_str_has_prefix(mode, "r")) { cr = 255; cg = 48; cb = 48; }
        else if (g_str_has_prefix(mode, "g")) { cr = 48; cg = 255; cb = 48; }
        else if (g_str_has_prefix(mode, "b")) { cr = 48; cg = 48; cb = 255; }
        else { cr = 255; cg = 255; cb = 255; }
        unsigned split_x = (cw * (unsigned)pct) / 100;
        uint16_t bg = zr_scene_srgb_lut[96];
        uint16_t lr = zr_scene_srgb_lut[cr], lg = zr_scene_srgb_lut[cg], lb = zr_scene_srgb_lut[cb];
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                if (cx < split_x) {
                    zr_scene_set_cell(samples, w, cx, cy, lr, lg, lb);
                } else {
                    zr_scene_set_cell(samples, w, cx, cy, bg, bg, bg);
                }
            }
        }
    } else if (g_str_has_prefix(spec, "underexposed")) {
        int val = 20;
        const char *colon = strchr(spec, ':');
        if (colon) { val = CLAMP(atoi(colon + 1), 0, 80); }
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                uint8_t v = (uint8_t)CLAMP(val + (int)(cx * 12 / cw) - 6, 0, 255);
                uint16_t lin = zr_scene_srgb_lut[v];
                zr_scene_set_cell(samples, w, cx, cy, lin, lin, lin);
            }
        }
    } else if (g_str_has_prefix(spec, "solid:")) {
        int r = 128, g = 128, b = 128;
        sscanf(spec + 6, "%d,%d,%d", &r, &g, &b);
        uint16_t lr = zr_scene_srgb_lut[CLAMP(r, 0, 255)];
        uint16_t lg = zr_scene_srgb_lut[CLAMP(g, 0, 255)];
        uint16_t lb = zr_scene_srgb_lut[CLAMP(b, 0, 255)];
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                zr_scene_set_cell(samples, w, cx, cy, lr, lg, lb);
            }
        }
    } else if (g_str_has_prefix(spec, "motion")) {
        double speed = 1.0;
        const char *colon = strchr(spec, ':');
        if (colon) { speed = CLAMP(atof(colon + 1), 0.1, 10.0); }
        double t = (double)now_ns * 1e-9 * speed;
        double phase = fmod(t * 0.5, 1.0);
        if (phase < 0) { phase += 1.0; }
        unsigned bx = (unsigned)(phase * (cw - 80));
        unsigned by = (unsigned)((0.5 + 0.35 * sin(t * 2.0)) * (ch - 80));
        uint16_t bg = zr_scene_srgb_lut[56];
        uint16_t fg_r = zr_scene_srgb_lut[245], fg_g = zr_scene_srgb_lut[185], fg_b = zr_scene_srgb_lut[35];
        uint16_t bar = zr_scene_srgb_lut[220];
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                if (cx >= bx && cx < bx + 80 && cy >= by && cy < by + 80) {
                    zr_scene_set_cell(samples, w, cx, cy, fg_r, fg_g, fg_b);
                } else if (cx >= bx + 36 && cx < bx + 44) {
                    zr_scene_set_cell(samples, w, cx, cy, bar, bg, bg);
                } else {
                    zr_scene_set_cell(samples, w, cx, cy, bg, bg, bg);
                }
            }
        }
    } else if (g_str_has_prefix(spec, "noise")) {
        int sigma = -1;
        const char *colon = strchr(spec, ':');
        if (colon) { sigma = CLAMP(atoi(colon + 1), 0, 4096); }
        if (sigma < 0) {
            /* Scale noise by P3 sensor gain (default ~200 at 1x, up to 2400 at high ISO) */
            double gain_f = 1.0;
            if (s->zr_sensor_gain_q16) {
                gain_f = (double)s->zr_sensor_gain_q16 / 65536.0;
            } else if (s->zr_sensor_regs[0x40] || s->zr_sensor_regs[0x41]) {
                unsigned code = s->zr_sensor_regs[0x40] | ((unsigned)s->zr_sensor_regs[0x41] << 8);
                gain_f = pow(2.0, ((double)code - 199.0) / 405.0);
            }
            sigma = (int)CLAMP(120.0 * sqrt(MAX(gain_f, 0.25)), 40.0, 2400.0);
        }
        uint32_t rng = s->zr_scene.rng ? s->zr_scene.rng : 0x12345678u;
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                uint8_t base_s = cy < ch / 2 ? 128 : (uint8_t)(cx * 220 / cw + 16);
                int base = zr_scene_srgb_lut[base_s];
                uint32_t u = zr_scene_xorshift32(&rng);
                int n0 = ((int)(u & 0xff) + (int)((u >> 8) & 0xff) - 255) * sigma / 255;
                int n1 = ((int)((u >> 16) & 0xff) + (int)((u >> 24) & 0xff) - 255) * sigma / 255;
                uint16_t r = (uint16_t)CLAMP(base + n0, 0, 16383);
                uint16_t g = (uint16_t)CLAMP(base + (n0 + n1) / 2, 0, 16383);
                uint16_t b = (uint16_t)CLAMP(base + n1, 0, 16383);
                zr_scene_set_cell(samples, w, cx, cy, r, g, b);
            }
        }
        s->zr_scene.rng = rng;
    } else if (g_str_has_prefix(spec, "flash")) {
        int period_ms = 2000;
        const char *colon = strchr(spec, ':');
        if (colon) { period_ms = CLAMP(atoi(colon + 1), 200, 30000); }
        double t_ms = (double)now_ns * 1e-6;
        double phase = fmod(t_ms, (double)period_ms) / (double)period_ms;
        uint8_t v = (phase < 0.5) ? (uint8_t)(32 + 208 * (phase * 2.0))
                                  : (uint8_t)(240 - 208 * ((phase - 0.5) * 2.0));
        uint16_t lin = zr_scene_srgb_lut[v];
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                zr_scene_set_cell(samples, w, cx, cy, lin, lin, lin);
            }
        }
    } else if (strcmp(spec, "lutchart") == 0) {
        /* A new number for every RAW frame, modulo 256. */
        for (unsigned cy = 0; cy < ch; cy++) {
            for (unsigned cx = 0; cx < cw; cx++) {
                uint8_t c[3];
                zr_lutchart_cell((unsigned)s->zr_scene.frames, cx, cy, c);
                zr_scene_set_cell(samples, w, cx, cy, zr_scene_srgb_lut[c[0]],
                                  zr_scene_srgb_lut[c[1]], zr_scene_srgb_lut[c[2]]);
            }
        }
    } else if (g_str_has_prefix(spec, "sweep")) {
        /* Exposure sweep for scopes: the whole frame travels from deep
         * underexposure to hard clipping and back, in linear light, so the
         * histogram, waveform, zebra and false colour see every level.
         * sweep[:period_s], default 20 s of guest time, -6 EV .. +4 EV.
         * Top: smooth ramp. Middle: 16 grey steps. Bottom: colour patches.
         * A thin mid-grey bar crosses the frame once per period. */
        static const uint8_t patch[6][3] = {
            {200, 60, 50}, {60, 170, 70}, {50, 80, 200},
            {210, 160, 130}, {220, 210, 60}, {128, 128, 128}
        };
        double period_s = 20.0;
        const char *colon = strchr(spec, ':');
        if (colon) { period_s = CLAMP(atof(colon + 1), 2.0, 600.0); }
        double phase = fmod((double)now_ns * 1e-9, period_s) / period_s;
        double tri = phase < 0.5 ? phase * 2.0 : 2.0 - phase * 2.0;
        double gain = pow(2.0, -6.0 + 10.0 * tri);
        unsigned bar = (unsigned)(phase * cw), bar_w = MAX(4U, cw / 100);
        for (unsigned cy = 0; cy < ch; cy++) {
            unsigned band = cy < ch / 2 ? 0 : cy < ch * 7 / 10 ? 1 : 2;
            for (unsigned cx = 0; cx < cw; cx++) {
                uint8_t r, g, b;
                if (cx >= bar && cx < bar + bar_w) {
                    r = g = b = 128;
                } else if (band == 0) {
                    r = g = b = (uint8_t)(cx * 255 / (cw - 1));
                } else if (band == 1) {
                    r = g = b = (uint8_t)((cx * 16 / cw) * 17);
                } else {
                    const uint8_t *c = patch[MIN(5U, cx * 6 / cw)];
                    r = c[0]; g = c[1]; b = c[2];
                }
                zr_scene_set_cell(samples, w, cx, cy,
                    (uint16_t)MIN(16383.0, zr_scene_srgb_lut[r] * gain),
                    (uint16_t)MIN(16383.0, zr_scene_srgb_lut[g] * gain),
                    (uint16_t)MIN(16383.0, zr_scene_srgb_lut[b] * gain));
            }
        }
    } else if (g_str_has_prefix(spec, "faces")) {
        const char *colon = strchr(spec, ':');
        zr_scene_parse_faces(s, colon ? colon + 1 : NULL);
        uint16_t bg_r = zr_scene_srgb_lut[68], bg_g = zr_scene_srgb_lut[76], bg_b = zr_scene_srgb_lut[88];
        uint16_t sk_r = zr_scene_srgb_lut[218], sk_g = zr_scene_srgb_lut[168], sk_b = zr_scene_srgb_lut[136];
        uint16_t dk_r = zr_scene_srgb_lut[36], dk_g = zr_scene_srgb_lut[28], dk_b = zr_scene_srgb_lut[24];
        uint16_t lp_r = zr_scene_srgb_lut[175], lp_g = zr_scene_srgb_lut[92], lp_b = zr_scene_srgb_lut[88];
        for (unsigned cy = 0; cy < ch; cy++) {
            int ny = (int)(cy * 1000 / ch);
            for (unsigned cx = 0; cx < cw; cx++) {
                int nx = (int)(cx * 1000 / cw);
                uint16_t r = bg_r, g = bg_g, b = bg_b;
                for (unsigned fi = 0; fi < s->zr_scene.face_count; fi++) {
                    const ZrSceneFace *f = &s->zr_scene.faces[fi];
                    double dx = (double)(nx - f->x) / (f->w * 0.5);
                    double dy = (double)(ny - f->y) / (f->h * 0.5);
                    if (dx * dx + dy * dy <= 1.0) {
                        r = sk_r; g = sk_g; b = sk_b;
                        /* Eyes */
                        double el = (dx + 0.35) * (dx + 0.35) / 0.03 + (dy + 0.18) * (dy + 0.18) / 0.015;
                        double er = (dx - 0.35) * (dx - 0.35) / 0.03 + (dy + 0.18) * (dy + 0.18) / 0.015;
                        if (el <= 1.0 || er <= 1.0) {
                            r = dk_r; g = dk_g; b = dk_b;
                        } else if (dy > 0.30 && dy < 0.48 && fabs(dx) < 0.32) {
                            r = lp_r; g = lp_g; b = lp_b;
                        }
                        break;
                    }
                }
                zr_scene_set_cell(samples, w, cx, cy, r, g, b);
            }
        }
    } else {
        return false;
    }

    zr_scene_recompute_stats(s);
    return true;
}

static void zr_scene_invalidate_caches(NikonZ9State *s)
{
    s->zr_scene.epoch++;
    s->zr_scene.frames++;
    for (unsigned ch = 0; ch < 3; ch++) {
        g_free(s->raw_pipeline_cache[ch]);
        s->raw_pipeline_cache[ch] = NULL;
    }
}

static bool zr_scene_apply(NikonZ9State *s, const char *value, Error **errp)
{
    if (!value || !*value || strcmp(value, "fixture") == 0) {
        if (s->zr_scene.fixture_backup) {
            if (s->raw_pixels && s->raw_pixels != s->zr_scene.fixture_backup) {
                nikon_raw_pixels_free(s->raw_pixels);
            }
            s->raw_pixels = s->zr_scene.fixture_backup;
            s->zr_scene.fixture_backup = NULL;
            /* rgb_mean and rgb_clip_permille must describe the fixture, not
             * the scene that was just left. The fixture keeps its own zones. */
            zr_scene_recompute_stats(s);
            memcpy(s->statistics_means, s->zr_scene.fixture_means, sizeof(s->statistics_means));
            s->statistics_black = s->zr_scene.fixture_black;
            s->statistics_white = s->zr_scene.fixture_white;
            zr_scene_invalidate_caches(s);
        }
        if (s->zr_scene.seq_paths) {
            g_ptr_array_free(s->zr_scene.seq_paths, true);
            s->zr_scene.seq_paths = NULL;
        }
        g_free(s->zr_scene.spec);
        s->zr_scene.spec = g_strdup("fixture");
        s->zr_scene.active = false;
        s->zr_scene.animated = false;
        s->zr_scene.face_count = 0;
        return true;
    }

    /* Before any state changes: a mistyped channel is an error, not white. */
    if (g_str_has_prefix(value, "clip-") &&
        (!value[5] || !strchr("rgbw", value[5]) || (value[6] && value[6] != ':'))) {
        error_setg(errp, "zr-scene: use clip-r, clip-g, clip-b or clip-w[:percent], not '%s'", value);
        return false;
    }

    bool animated = g_str_has_prefix(value, "motion") ||
                    g_str_has_prefix(value, "noise") ||
                    g_str_has_prefix(value, "flash") ||
                    g_str_has_prefix(value, "sweep") ||
                    strcmp(value, "lutchart") == 0 ||
                    g_str_has_prefix(value, "seq:");
    GPtrArray *old_paths = s->zr_scene.seq_paths;
    unsigned old_index = s->zr_scene.seq_index;
    s->zr_scene.seq_paths = NULL;
    s->zr_scene.seq_index = 0;
    if (g_str_has_prefix(value, "seq:") && !zr_scene_scan_seq(s, value + 4)) {
        s->zr_scene.seq_paths = old_paths;
        s->zr_scene.seq_index = old_index;
        error_setg(errp, "zr-scene: no .raw NZ9RAW1 files found in '%s'", value + 4);
        return false;
    }
    char *old_spec = s->zr_scene.spec;
    s->zr_scene.spec = g_strdup(value);
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (!zr_scene_render(s, now)) {
        if (s->zr_scene.seq_paths) {
            g_ptr_array_free(s->zr_scene.seq_paths, true);
        }
        s->zr_scene.seq_paths = old_paths;
        s->zr_scene.seq_index = old_index;
        g_free(s->zr_scene.spec);
        s->zr_scene.spec = old_spec;
        error_setg(errp, "zr-scene: invalid or unreadable scene '%s'", value);
        return false;
    }
    g_free(old_spec);
    if (old_paths) {
        g_ptr_array_free(old_paths, true);
    }
    /* The face injector and PDAF contrast ROI both follow this list. */
    if (!g_str_has_prefix(value, "faces")) {
        s->zr_scene.face_count = 0;
    }
    s->zr_scene.active = true;
    s->zr_scene.animated = animated;
    s->zr_scene.last_tick_ns = now;
    zr_scene_invalidate_caches(s);
    return true;
}

static void zr_scene_tick(NikonZ9State *s)
{
    if (!s->zr_scene.active || !s->zr_scene.animated) {
        return;
    }
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t period = s->raw_tick_ns ? s->raw_tick_ns : 33333333ULL;
    /* apply rendered the initial frame even if virtual time was zero. */
    if (now < s->zr_scene.last_tick_ns + period) {
        return;
    }
    if (zr_scene_render(s, now)) {
        s->zr_scene.last_tick_ns = now;
        zr_scene_invalidate_caches(s);
    }
}

static char *get_zr_scene(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    return g_strdup(s->zr_scene.spec ?: (s->zr_scene.pending_spec ?: "fixture"));
}

static void set_zr_scene(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (!s->raw_pixels && !s->zr_scene.fixture_backup) {
        /* Before realization: defer until after statistics_load() */
        g_free(s->zr_scene.pending_spec);
        s->zr_scene.pending_spec = g_strdup(value ?: "fixture");
        return;
    }
    zr_scene_apply(s, value, errp);
}

static char *get_zr_scene_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    GString *out = g_string_new(NULL);
    g_string_append_printf(out,
        "{\"active\":%s,\"spec\":\"%s\",\"epoch\":%" PRIu64 ",\"frames\":%" PRIu64
        ",\"animated\":%s,\"width\":%u,\"height\":%u"
        ",\"seq_count\":%u,\"seq_index\":%u"
        ",\"rgb_mean\":[%.2f,%.2f,%.2f],\"rgb_clip_permille\":[%u,%u,%u],\"faces\":[",
        s->zr_scene.active ? "true" : "false",
        s->zr_scene.spec ? s->zr_scene.spec : "fixture",
        s->zr_scene.epoch, s->zr_scene.frames,
        s->zr_scene.animated ? "true" : "false",
        s->raw_pixels ? s->raw_pixels->width : 0,
        s->raw_pixels ? s->raw_pixels->height : 0,
        s->zr_scene.seq_paths ? s->zr_scene.seq_paths->len : 0,
        s->zr_scene.seq_index,
        s->zr_scene.rgb_mean[0], s->zr_scene.rgb_mean[1], s->zr_scene.rgb_mean[2],
        s->zr_scene.rgb_clip_permille[0], s->zr_scene.rgb_clip_permille[1],
        s->zr_scene.rgb_clip_permille[2]);
    for (unsigned i = 0; i < s->zr_scene.face_count; i++) {
        const ZrSceneFace *f = &s->zr_scene.faces[i];
        g_string_append_printf(out, "%s{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}",
                               i ? "," : "", f->x, f->y, f->w, f->h);
    }
    g_string_append(out, "]}");
    return g_string_free(out, false);
}

static void zr_scene_cleanup(NikonZ9State *s)
{
    if (s->zr_scene.fixture_backup && s->zr_scene.fixture_backup != s->raw_pixels) {
        nikon_raw_pixels_free(s->zr_scene.fixture_backup);
        s->zr_scene.fixture_backup = NULL;
    }
    if (s->zr_scene.seq_paths) {
        g_ptr_array_free(s->zr_scene.seq_paths, true);
        s->zr_scene.seq_paths = NULL;
    }
    g_free(s->zr_scene.spec);
    s->zr_scene.spec = NULL;
    g_free(s->zr_scene.pending_spec);
    s->zr_scene.pending_spec = NULL;
}

#endif /* ZR_SCENE_IMPL_DEFINED */
#endif /* ZR_SCENE_IMPL */
