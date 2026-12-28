/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional PDAF / AF-stats hardware model for Nikon ZR C2.00 lab.
 *
 * Opt-in via QOM property "zr-pdaf-model" (default false, zero impact on
 * default regression).
 *
 * Models the C2.00 PDAF / AF-stats hardware path:
 *  1. NOR resource group 0x14 (0x46e00000..0x46e9fffc) MIIN..ENDM framing
 *     so AFSVC (0x40fc5350) receives 0x043b0045(section 0x48) and completes
 *     boot initialization ([0xa03898c67] = 1).
 *  2. Zone correlation results (nikon-zr-pdaf-zones.h) of the synthetic scene
 *     (zr-scene) at the current focus encoder position (zr-lens-af), written
 *     to the PDAF DMA buffers of the LV frame ring.
 *  3. Stripe completion interrupts. Every live view frame start (150c group1
 *     bit31 -> 0x41045ea0) zeroes the stripe counter of the next bank; the
 *     hardware then reports each finished row of zones with 150c group5
 *     (status 0x324, mask 0x320, SPI 0x10a) bit15 -> message 0x041d000b ->
 *     0x41045e60, which counts it and wakes the PDAF task 0x410456b8. Without
 *     it the task waits three frames and drops the measurement.
 *  4. Contrast AF statistics (nikon-zr-af-contrast.h) of the AF windows the
 *     ring entry asks for. AF-S ends with a contrast scan and never confirms
 *     focus when these stay zero.
 */
#ifndef ZR_PDAF_TYPES
#define ZR_PDAF_TYPES

#define ZR_PDAF_NOR_GROUP14_OFF  0x06e00000U /* 0x46e00000 - 0x40000000 */
#define ZR_PDAF_NOR_GROUP14_END  0x06e9fffcU /* 0x46e9fffc - 0x40000000 */
#define ZR_PDAF_BUF_SIZE         0x002a7400U /* 2.78 MiB PDAF sensor DMA */
#define ZR_PDAF_STRIPE_CAUSE     0x8000u     /* 150c group5 */
#define ZR_PDAF_STRIPE_FIRST_NS  5000000     /* frame start to the first row: readout */
#define ZR_PDAF_STRIPE_NEXT_NS   1500000     /* a 13 row grid ends within a 30p frame */
#define ZR_PDAF_RING_BASE_ADDR   UINT64_C(0xa03aa2370) /* 8 x 0x958 entries */
#define ZR_PDAF_RING_STRIDE      0x958U
#define ZR_PDAF_RING_COUNT_ADDR  UINT64_C(0xa03aa2368)
#define ZR_PDAF_RING_HEAD_ADDR   UINT64_C(0xa02943da0)
#define ZR_PDAF_AF_STATE_ADDR    UINT64_C(0xa03ab828c)
#define ZR_PDAF_AF_READY_ADDR    UINT64_C(0xa03ab8460)
#define ZR_PDAF_BLOCKER_ADDR     UINT64_C(0xa03f187c0) /* bit 0x12 = 0x32 */
#define ZR_PDAF_AF_FLAGS_ADDR    UINT64_C(0xa03f0a480) /* bit 0x40 = AF run */
#define ZR_PDAF_M55_ADDR         UINT64_C(0xa03c50890) /* 0x04190055 payload */

#define ZR_PDAF_RING_ENTRIES     8
/* Correlation samples * 256 per focus encoder step. Model parameter chosen by
 * the behaviour of the firmware's AF loop, not a measured property of the camera:
 * the firmware converts 1:1 at 8 with a standing lens, but the loop settles best
 * at 4. */
#define ZR_PDAF_PHASE_Q8         4

#include "nikon-zr-pdaf-zones.h"
#include "nikon-zr-af-contrast.h"

typedef struct ZrPdafState {
    bool enabled;
    bool nor_framed;
    QEMUTimer *boot_timer;
    int32_t target_focus_pos;
    int32_t last_defocus;
    uint32_t last_contrast;
    uint64_t last_buf_pa;
    uint64_t last_scene_epoch, input_frame;
    int32_t last_rendered_defocus;
    uint64_t frames;
    uint64_t dma_writes;
    uint64_t stripe_events, stripe_acks;
    uint32_t stripe_pending;
    unsigned stripes_left;
    QEMUTimer *stripe_timer;
    qemu_irq irq;
    uint8_t *render;                /* zone grid at last_rendered_defocus */
    int64_t filled_ns;              /* latest queued frame with its data in place */
    bool frame_due;
    ZrPdafZone *zone;               /* scene correlation, cols * rows */
    const void *scanned;
    unsigned cols, rows, rendered_stride;
    uint64_t scans, renders;
    uint8_t cdaf_request[0x5c];     /* AF windows of the ring entry, +0x58..+0xb3 */
    const void *cdaf_scanned;
    uint64_t cdaf_epoch, cdaf_input_frame, cdaf_writes;
    ZrCdafSums cdaf_along[ZR_CDAF_WINDOWS], cdaf_across[ZR_CDAF_WINDOWS], cdaf_cell[ZR_CDAF_CELLS];
} ZrPdafState;

#endif /* ZR_PDAF_TYPES */

#ifdef ZR_PDAF_IMPL
#ifndef ZR_PDAF_IMPL_DONE
#define ZR_PDAF_IMPL_DONE

#include "nikon-host-rows.h"

static void zr_pdaf_apply_nor_group14(NikonZ9State *s)
{
    if (!s->zr_pdaf.enabled || s->zr_pdaf.nor_framed) {
        return;
    }
    if (!(s->image_ram.ram || s->image_ram.rom_device)) {
        return;
    }
    uint8_t *img = memory_region_get_ram_ptr(&s->image_ram);
    if (!img) {
        return;
    }
    /* Preserve 0x46e00100..0x46e001ff (ACCELE orientation resource); only
     * frame the outer MIIN..ENDM markers of NOR resource group 0x14. */
    memcpy(img + ZR_PDAF_NOR_GROUP14_OFF, "MIIN", 4);
    memcpy(img + ZR_PDAF_NOR_GROUP14_END, "ENDM", 4);
    memory_region_set_dirty(&s->image_ram, ZR_PDAF_NOR_GROUP14_OFF, 4);
    memory_region_set_dirty(&s->image_ram, ZR_PDAF_NOR_GROUP14_END, 4);
    s->zr_pdaf.nor_framed = true;
}

static void zr_pdaf_boot_tick(void *opaque)
{
    NikonZ9State *s = NIKON_Z9_LAB(opaque);
    zr_pdaf_apply_nor_group14(s);
}

static uint32_t zr_pdaf_scene_contrast(NikonZ9State *s)
{
    /* Derive contrast metric (0..1000) from current RAW scene or face ROI. */
    const NikonRawPixels *raw = s->raw_pixels;
    if (!raw || !raw->samples || raw->width < 16 || raw->height < 16) {
        return 750;
    }
    unsigned x0 = raw->width / 4, x1 = (raw->width * 3) / 4;
    unsigned y0 = raw->height / 4, y1 = (raw->height * 3) / 4;
    if (s->zr_scene.face_count > 0) {
        const ZrSceneFace *f = &s->zr_scene.faces[0];
        int cx = (f->x * (int)raw->width) / 1000;
        int cy = (f->y * (int)raw->height) / 1000;
        int hw = MAX(16, (f->w * (int)raw->width) / 2000);
        int hh = MAX(16, (f->h * (int)raw->height) / 2000);
        x0 = (unsigned)CLAMP(cx - hw, 0, (int)raw->width - 2);
        x1 = (unsigned)CLAMP(cx + hw, (int)x0 + 2, (int)raw->width);
        y0 = (unsigned)CLAMP(cy - hh, 0, (int)raw->height - 2);
        y1 = (unsigned)CLAMP(cy + hh, (int)y0 + 2, (int)raw->height);
    }
    uint32_t smin = 0xffff, smax = 0;
    unsigned sy_step = MAX(1U, (y1 - y0) / 16);
    unsigned sx_step = MAX(1U, (x1 - x0) / 16);
    for (unsigned y = y0; y < y1; y += sy_step) {
        const uint16_t *row = raw->samples + (size_t)y * raw->width;
        for (unsigned x = x0; x < x1; x += sx_step) {
            uint32_t v = row[x];
            if (v < smin) { smin = v; }
            if (v > smax) { smax = v; }
        }
    }
    uint32_t white = raw->white > 0 ? raw->white : 16383;
    uint32_t contrast = (uint32_t)(((uint64_t)(smax - smin) * 1000) / white);
    return CLAMP(contrast, 150U, 1000U);
}

/* The firmware stamps every frame with CNTPCT / 24. Convert the stamps
 * back to the virtual clock used for the focus encoder history. A count
 * takes 41 ns in the integer timer mode and 1/24 MHz in exact mode. */
static unsigned zr_pdaf_ns_per_us(void)
{
    return gt_exact_cntfrq_enabled() ? 1000 : 24 * 41;
}

/* The lens position a buffer shows, before the time of its frame. Model parameter
 * as well: fitted to the firmware's focus plane records (33..40 ms). */
#define ZR_PDAF_EXPOSURE_NS      36000000

typedef struct ZrPdafFrame {
    uint64_t entry, buf;            /* ring entry, PDAF buffer */
    int64_t ns;                     /* virtual time of its sensor VD */
} ZrPdafFrame;

static uint64_t zr_pdaf_entry_buf(uint64_t entry)
{
    uint64_t pa;
    cpu_physical_memory_read(entry + 0xf8, &pa, 8);
    pa = le64_to_cpu(pa);
    return (pa >= UINT64_C(0xe00000000) && pa < UINT64_C(0xe40000000)) ? pa - UINT64_C(0x400000000) : pa;
}

/* The latest frame in the ring (+8: its time in us) and the two that follow:
 * the buffers take turns and the frames keep their distance. The firmware adds
 * a frame to the ring only after its successor has started and reads the
 * buffer of that successor right away. */
static bool zr_pdaf_ring(NikonZ9State *s, ZrPdafFrame *last, ZrPdafFrame next[2])
{
    uint64_t us[ZR_PDAF_RING_ENTRIES], newest = 0, before = 0;
    uint64_t buf[ZR_PDAF_RING_ENTRIES];
    unsigned ns_per_us = zr_pdaf_ns_per_us();
    uint32_t count = 0;
    if (!dma_ram_range(s, ZR_PDAF_RING_COUNT_ADDR, 4) ||
        !dma_ram_range(s, ZR_PDAF_RING_BASE_ADDR, ZR_PDAF_RING_ENTRIES * ZR_PDAF_RING_STRIDE)) {
        return false;
    }
    cpu_physical_memory_read(ZR_PDAF_RING_COUNT_ADDR, &count, 4);
    count = MIN(le32_to_cpu(count), ZR_PDAF_RING_ENTRIES);
    for (unsigned i = 0; i < count; i++) {
        uint64_t entry = ZR_PDAF_RING_BASE_ADDR + i * ZR_PDAF_RING_STRIDE;
        cpu_physical_memory_read(entry + 8, &us[i], 8);
        us[i] = le64_to_cpu(us[i]);
        buf[i] = zr_pdaf_entry_buf(entry);
        if (us[i] >= newest) {
            before = newest;
            newest = us[i];
            *last = (ZrPdafFrame) { entry, buf[i], (int64_t)(us[i] * ns_per_us) };
        } else if (us[i] > before) {
            before = us[i];
        }
    }
    if (!newest) {
        return false;
    }
    uint64_t oldest[2] = { UINT64_MAX, UINT64_MAX };
    for (unsigned k = 0; k < 2; k++) {
        next[k] = *last;
        next[k].ns += (before ? newest - before : 0) * (k + 1) * ns_per_us;
    }
    for (unsigned i = 0; i < count; i++) {
        uint64_t used = us[i];
        for (unsigned j = 0; j < count; j++) {
            used = buf[j] == buf[i] && us[j] > used ? us[j] : used;
        }
        if (used < oldest[0]) {
            oldest[1] = oldest[0];
            next[1].buf = next[0].buf;
            oldest[0] = used;
            next[0].buf = buf[i];
        } else if (used < oldest[1] && buf[i] != next[0].buf) {
            oldest[1] = used;
            next[1].buf = buf[i];
        }
    }
    return true;
}

/* Workers only read the current host image and write disjoint rows of the
 * correlation grid. The vCPU publishes the DMA buffer after the join. */
typedef struct ZrPdafScan {
    ZrPdafZone *zone;
    const NikonRawPixels *raw;
    unsigned cols, rows;
} ZrPdafScan;

static void zr_pdaf_scan_rows(void *opaque, unsigned begin, unsigned end)
{
    const ZrPdafScan *job = opaque;
    const NikonRawPixels *raw = job->raw;
    for (unsigned y = begin; y < end; y++) {
        for (unsigned x = 0; x < job->cols; x++) {
            zr_pdaf_zone_scan(&job->zone[y * job->cols + x], raw->samples,
                              raw->width, raw->height, raw->white, x, y, job->cols, job->rows);
        }
    }
}

/* Entry +0xf8 buffer, +0x144 zone stride, +0x148 row stride, +0x14c first byte
 * after the zone grid. Three buffers take turns. The firmware combines each
 * measurement with the lens position at the time of its frame, so a buffer
 * holds the defocus of its own frame. */
static void zr_pdaf_fill(NikonZ9State *s, const ZrPdafFrame *frame, int32_t defocus)
{
    ZrPdafState *p = &s->zr_pdaf;
    const NikonRawPixels *raw = s->raw_pixels;
    uint64_t pa = frame->buf;
    uint32_t g[3];
    cpu_physical_memory_read(frame->entry + 0x144, g, sizeof(g));
    uint32_t zone = le32_to_cpu(g[0]), row = le32_to_cpu(g[1]), end = le32_to_cpu(g[2]);
    if (pa < UINT64_C(0xa00000000) || !dma_ram_range(s, pa, ZR_PDAF_BUF_SIZE) ||
        !raw || !raw->samples || raw->width < 64 || raw->height < 64 || !raw->white ||
        !zone || zone % ZR_PDAF_RECORD || !row || row % zone || end < row || end > ZR_PDAF_BUF_SIZE ||
        end / zone > ZR_PDAF_GRID_MAX) {
        return;
    }
    unsigned cols = row / zone, rows = end / row, zones = cols * rows;
    bool resized = p->cols != cols || p->rows != rows;
    /* The temporal input can stamp new samples without replacing the scene. */
    bool scan = resized || s->zr_scene.epoch != p->last_scene_epoch ||
                s->raw_temporal_input_frames != p->input_frame || raw != p->scanned;
    if (scan) {
        if (resized) {
            p->zone = g_renew(ZrPdafZone, p->zone, zones);
        }
        ZrPdafScan job = { p->zone, raw, cols, rows };
        nikon_rows_run(zr_pdaf_scan_rows, &job, rows, 1);
        p->cols = cols;
        p->rows = rows;
        p->last_scene_epoch = s->zr_scene.epoch;
        p->input_frame = s->raw_temporal_input_frames;
        p->scanned = raw;
        p->scans++;
    }
    if (scan || defocus != p->last_rendered_defocus || p->rendered_stride != zone || !p->render) {
        /* Each record overwrites all its bytes. Only a layout change can
         * leave stale tail data after the final zone. */
        if (!p->render) {
            p->render = g_malloc0(ZR_PDAF_BUF_SIZE);
        } else if (resized || p->rendered_stride != zone) {
            memset(p->render, 0, ZR_PDAF_BUF_SIZE);
        }
        for (unsigned i = 0; i < zones; i++) {
            for (unsigned k = 0; k < zone / ZR_PDAF_RECORD; k++) {
                zr_pdaf_zone_record(&p->zone[i], k, defocus * ZR_PDAF_PHASE_Q8, p->render + i * zone + k * ZR_PDAF_RECORD);
            }
        }
        p->last_rendered_defocus = defocus;
        p->rendered_stride = zone;
        p->renders++;
    }
    cpu_physical_memory_write(pa, p->render, ZR_PDAF_BUF_SIZE);
    p->dma_writes++;
    p->last_buf_pa = pa;
}

/* Contrast statistics. Entry +0x38 buffer, +0x58 three pairs of windows
 * (x0 y0 x1 y1 w h along the line, then across), +0xa0 windows valid, +0xa1
 * their number, +0xa2 first grid cell in the same form, +0xb2 grid valid. */
static void zr_pdaf_fill_contrast(NikonZ9State *s, uint64_t entry, int32_t defocus)
{
    ZrPdafState *p = &s->zr_pdaf;
    const NikonRawPixels *raw = s->raw_pixels;
    uint64_t pa;
    uint8_t request[sizeof(p->cdaf_request)];
    if (!raw || !raw->samples || raw->width < 64 || raw->height < 64 || !raw->white) {
        return;
    }
    cpu_physical_memory_read(entry + 0x38, &pa, 8);
    cpu_physical_memory_read(entry + 0x58, request, sizeof(request));
    pa = le64_to_cpu(pa);
    if (pa < UINT64_C(0xa00000000) || !dma_ram_range(s, pa, ZR_CDAF_BUF_SIZE)) {
        return;
    }
    const uint8_t *valid = request + 0x48, *cell = request + 0x4a;
    if (!valid[0] && !request[0x5a]) {
        return;
    }
    if (memcmp(request, p->cdaf_request, sizeof(request)) || p->cdaf_scanned != raw ||
        p->cdaf_epoch != s->zr_scene.epoch || p->cdaf_input_frame != s->raw_temporal_input_frames) {
        for (unsigned i = 0; i < 2 * ZR_CDAF_WINDOWS; i++) {
            const uint8_t *w = request + 12 * i;
            ZrCdafWindow rect = { lduw_le_p(w), lduw_le_p(w + 2), lduw_le_p(w + 4), lduw_le_p(w + 6) };
            zr_cdaf_scan(i & 1 ? &p->cdaf_across[i / 2] : &p->cdaf_along[i / 2], raw->samples, raw->width,
                         raw->height, raw->white, &rect, i & 1);
        }
        for (unsigned i = 0; i < ZR_CDAF_CELLS; i++) {
            uint16_t w = lduw_le_p(cell + 8), h = lduw_le_p(cell + 10);
            uint16_t x = lduw_le_p(cell) + i % 9 * w, y = lduw_le_p(cell + 2) + i / 9 * h;
            ZrCdafWindow rect = { x, y, x + w, y + h };
            zr_cdaf_scan(&p->cdaf_cell[i], raw->samples, raw->width, raw->height, raw->white, &rect, false);
        }
        memcpy(p->cdaf_request, request, sizeof(request));
        p->cdaf_scanned = raw;
        p->cdaf_epoch = s->zr_scene.epoch;
        p->cdaf_input_frame = s->raw_temporal_input_frames;
    }
    uint8_t out[ZR_CDAF_BUF_SIZE] = { 0 };
    for (unsigned i = 0; i < ZR_CDAF_WINDOWS; i++) {
        zr_cdaf_record(&p->cdaf_along[i], defocus, out + i * 0x28, 0x28);
        zr_cdaf_record_across(&p->cdaf_across[i], defocus, out + ZR_CDAF_ACROSS + i * 0x18);
    }
    for (unsigned i = 0; i < ZR_CDAF_CELLS; i++) {
        zr_cdaf_record(&p->cdaf_cell[i], defocus, out + ZR_CDAF_GRID + i * 0x20, 0x20);
    }
    cpu_physical_memory_write(pa, out, sizeof(out));
    p->cdaf_writes++;
}

static int32_t zr_pdaf_defocus(NikonZ9State *s, int64_t ns)
{
    ZRLensAFState *lens = &s->zr_lens_af_state;
    zr_lens_af_advance(lens, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    s->zr_pdaf.last_defocus = zr_lens_af_pos_at(lens, ns - ZR_PDAF_EXPOSURE_NS) - s->zr_pdaf.target_focus_pos;
    return s->zr_pdaf.last_defocus;
}

/* Runs before every row event: the buffers of the coming frames get the
 * expected measurement, a frame that has reached the ring the exact one. */
static void zr_pdaf_tick(NikonZ9State *s, bool frame_start)
{
    ZrPdafState *p = &s->zr_pdaf;
    ZrPdafFrame last, next[2];
    if (frame_start) {
        zr_pdaf_apply_nor_group14(s);
        p->frames++;
        p->last_contrast = zr_pdaf_scene_contrast(s);
    }
    if (!zr_pdaf_ring(s, &last, next)) {
        return;
    }
    if (last.ns != p->filled_ns) {
        int32_t defocus = zr_pdaf_defocus(s, last.ns);
        zr_pdaf_fill(s, &last, defocus);
        zr_pdaf_fill_contrast(s, last.entry, defocus);
        p->filled_ns = last.ns;
    }
    if (frame_start) {
        zr_pdaf_fill(s, &next[1], zr_pdaf_defocus(s, next[1].ns));
        zr_pdaf_fill(s, &next[0], zr_pdaf_defocus(s, next[0].ns));
    }
}

static void zr_pdaf_irq_update(NikonZ9State *s)
{
    if (s->zr_pdaf.irq) {
        qemu_set_irq(s->zr_pdaf.irq, !!(s->zr_pdaf.stripe_pending & s->engine_150c_init[0x320 / 4]));
    }
}

static void zr_pdaf_stripe_tick(void *opaque)
{
    NikonZ9State *s = NIKON_Z9_LAB(opaque);
    ZrPdafState *p = &s->zr_pdaf;
    zr_pdaf_tick(s, p->frame_due);
    if (p->frame_due) {
        p->frame_due = false;
        p->stripes_left = p->rows;
    }
    if (!p->stripes_left) {
        return;
    }
    if (!p->stripe_pending) {           /* one event per acknowledged event */
        p->stripe_pending = ZR_PDAF_STRIPE_CAUSE;
        p->stripe_events++;
        p->stripes_left--;
        zr_pdaf_irq_update(s);
    }
    timer_mod(p->stripe_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ZR_PDAF_STRIPE_NEXT_NS);
}

/* The guest acknowledged the frame start: this frame's rows of zones follow. */
static void zr_pdaf_frame_start(NikonZ9State *s)
{
    ZrPdafState *p = &s->zr_pdaf;
    if (!p->enabled || !p->stripe_timer) {
        return;
    }
    p->frame_due = true;
    p->stripes_left = 0;
    timer_mod(p->stripe_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ZR_PDAF_STRIPE_FIRST_NS);
}

static bool zr_pdaf_read(NikonZ9State *s, hwaddr addr, unsigned size, uint64_t *value)
{
    if (!s->zr_pdaf.enabled || size != 4 || (addr != 0x150c0324 && addr != 0x150c0328)) {
        return false;
    }
    *value = s->zr_pdaf.stripe_pending & (addr == 0x150c0324 ? s->engine_150c_init[0x320 / 4] : UINT32_MAX);
    return true;
}

static bool zr_pdaf_write(NikonZ9State *s, hwaddr addr, uint64_t value, unsigned size)
{
    if (!s->zr_pdaf.enabled || size != 4 || addr != 0x150c0324 || (value & ~(uint64_t)ZR_PDAF_STRIPE_CAUSE)) {
        return false;
    }
    s->zr_pdaf.stripe_acks += !!(s->zr_pdaf.stripe_pending & value);
    s->zr_pdaf.stripe_pending &= ~value;
    zr_pdaf_irq_update(s);
    return true;
}

static bool get_zr_pdaf_model(Object *obj, Error **errp)
{
    return NIKON_Z9_LAB(obj)->zr_pdaf.enabled;
}

static void set_zr_pdaf_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    s->zr_pdaf.enabled = value;
    if (value && s->zr_pdaf.target_focus_pos == 0) {
        s->zr_pdaf.target_focus_pos = 0x0280;
    }
}

static char *get_zr_pdaf_target(Object *obj, Error **errp)
{
    return g_strdup_printf("%d", NIKON_Z9_LAB(obj)->zr_pdaf.target_focus_pos);
}

static void set_zr_pdaf_target(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (value && *value) {
        long v = strtol(value, NULL, 0);
        s->zr_pdaf.target_focus_pos = (int32_t)CLAMP(v, 0x0144, 0x047c);
    }
}

static char *get_zr_pdaf_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    uint32_t af_state = 0, blocker = 0, af_flags = 0, m55_cnt = 0;
    uint32_t m55_valid = 0;
    uint16_t m55_center = 0x7fff;
    uint8_t af_ready = 0;
    if (dma_ram_range(s, ZR_PDAF_AF_STATE_ADDR, 4)) {
        cpu_physical_memory_read(ZR_PDAF_AF_STATE_ADDR, &af_state, 4);
        af_state = le32_to_cpu(af_state);
    }
    if (dma_ram_range(s, ZR_PDAF_AF_READY_ADDR, 1)) {
        cpu_physical_memory_read(ZR_PDAF_AF_READY_ADDR, &af_ready, 1);
    }
    if (dma_ram_range(s, ZR_PDAF_BLOCKER_ADDR, 4)) {
        cpu_physical_memory_read(ZR_PDAF_BLOCKER_ADDR, &blocker, 4);
        blocker = le32_to_cpu(blocker);
    }
    if (dma_ram_range(s, ZR_PDAF_AF_FLAGS_ADDR, 4)) {
        cpu_physical_memory_read(ZR_PDAF_AF_FLAGS_ADDR, &af_flags, 4);
        af_flags = le32_to_cpu(af_flags);
    }
    if (dma_ram_range(s, ZR_PDAF_M55_ADDR, 0x10 + 493 * 2)) {
        uint16_t grid[493];
        cpu_physical_memory_read(ZR_PDAF_M55_ADDR, &m55_cnt, 4);
        cpu_physical_memory_read(ZR_PDAF_M55_ADDR + 0x10, grid, sizeof(grid));
        m55_cnt = le32_to_cpu(m55_cnt);
        for (unsigned i = 0; i < 493; i++) {
            uint16_t v = le16_to_cpu(grid[i]);
            if (v != 0x7fff) {
                m55_valid++;
            }
        }
        m55_center = le16_to_cpu(grid[7 * 29 + 14]);
    }
    return g_strdup_printf(
        "{\"enabled\":%s,\"nor_framed\":%s,\"frames\":%" PRIu64
        ",\"dma_writes\":%" PRIu64 ",\"stripe_events\":%" PRIu64 ",\"stripe_acks\":%" PRIu64
        ",\"target_focus\":%d,\"focus_pos\":%d,\"defocus\":%d,\"contrast\":%u"
        ",\"last_buf\":\"0x%" PRIx64 "\",\"af_state\":\"0x%x\",\"af_ready\":%u"
        ",\"blocker\":\"0x%x\",\"af_flags\":\"0x%x\""
        ",\"m55_cnt\":%u,\"m55_valid\":%u,\"m55_center\":\"0x%04x\""
        ",\"zones\":%u,\"scans\":%" PRIu64 ",\"contrast_writes\":%" PRIu64
        ",\"renders\":%" PRIu64 ",\"zone_bytes\":%u,\"filled_ns\":%" PRId64
        ",\"ns_per_us\":%u}",
        s->zr_pdaf.enabled ? "true" : "false",
        s->zr_pdaf.nor_framed ? "true" : "false",
        s->zr_pdaf.frames, s->zr_pdaf.dma_writes, s->zr_pdaf.stripe_events, s->zr_pdaf.stripe_acks,
        s->zr_pdaf.target_focus_pos, s->zr_lens_af_state.focus_pos,
        s->zr_pdaf.last_defocus, s->zr_pdaf.last_contrast,
        s->zr_pdaf.last_buf_pa, af_state, af_ready, blocker, af_flags,
        m55_cnt, m55_valid, m55_center, s->zr_pdaf.cols * s->zr_pdaf.rows, s->zr_pdaf.scans, s->zr_pdaf.cdaf_writes,
        s->zr_pdaf.renders, s->zr_pdaf.rendered_stride, s->zr_pdaf.filled_ns, zr_pdaf_ns_per_us());
}

#endif /* ZR_PDAF_IMPL_DONE */
#endif /* ZR_PDAF_IMPL */
