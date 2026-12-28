/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Playback RAM job of the 1542 image pipeline (ZR C2.00, P7).
 *
 * After the 15e2 JPEG decode, playback programs input A1 (instance 1:
 * +3 = 0x71000010 8-bit NV16 / 0x31...... NV12, Y/C +20/+28, pitch +38/+3c,
 * size +4c/+50) and starts it with +4 = 0x5001: bits 8+k of +4 select the
 * outputs Bk (instances 3+k, Y/C +20/+28, pitch +38) with the resizer
 * geometry Fk (instances 15+k: f0 0/2 = NV12/NV16 output, in +18/+1c, out
 * +2c/+30, phase +8/+c, scale +10/+14 in 1/0x4000, shift +20). Observed:
 * 1920x1080 -> B4 1280x720 NV16 into the 1280x800 display buffer (y=40),
 * plus B6 (no RAM address: the statistics feed; skipped). A second job
 * +4 = 0x4001 (B6 only) runs the RGB matrix histogram of the same input.
 * Functional nearest sampling (as nikon-expeed-video-preview.h), linear
 * byte order; completion like the movie-stop preview job: A1 +4 low bits
 * cleared to 1 (done), pending[1] |= 0x11. Before this model the start
 * write was an unknown access, so no earlier behaviour changes.
 * Property engine1542-playback-model (default on). */
#ifndef NIKON_EXPEED_PLAYBACK_RESIZE_H
#define NIKON_EXPEED_PLAYBACK_RESIZE_H

static bool playback_span(NikonZ9State *s, uint64_t p, uint64_t n)
{
    return n && n <= 64 * MiB && dma_ram_range(s, p, n);
}

/* PLAY writes only the active bytes of each row. Reject disjoint bounding
 * spans cheaply, then intersect the two ordered sets of active rows. */
static bool playback_overlaps(uint64_t a, unsigned w, unsigned h, unsigned pitch,
                              uint64_t b, const WlRawWrite *old, unsigned rows)
{
    if (!h || !rows || !preview_overlap(a, (uint64_t)pitch * h,
                                        b, (uint64_t)old->pitch * rows)) {
        return false;
    }
    if (pitch == w && old->pitch == old->width) {
        return true;
    }
    while (h && rows) {
        if (preview_overlap(a, w, b, old->width)) {
            return true;
        }
        if (a < b) {
            a += pitch;
            h--;
        } else {
            b += old->pitch;
            rows--;
        }
    }
    return false;
}

static void playback_invalidate_plane(WlRawHistory *history, uint64_t start,
                                      unsigned w, unsigned h, unsigned pitch)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(history->writes); i++) {
        WlRawWrite *r = &history->writes[i];
        if (r->id && (playback_overlaps(start, w, h, pitch, r->y, r, r->height) ||
                      playback_overlaps(start, w, h, pitch, r->uv, r, r->height / 2))) {
            r->id = 0;
        }
    }
}

/* LCD refresh while a movie plays. The panel rate is not known; 30 Hz is enough
 * for the live view. During playback the firmware refills a display slot one
 * clip tick (20 ms at 50p, 16.7 ms at 59.94p) after it has chosen it for the
 * LCD. A slower scan then reads a slot that already holds a picture from about
 * 20 pictures later, so the clip flashes, depending on the phase at PLAY. */
#define PLAYBACK_LCD_PERIOD_NS 16666667
#define PLAYBACK_LCD_HOLD_NS INT64_C(500000000)

static unsigned playback_scan_period(NikonZ9State *s)
{
    bool movie = s->playback_movie_jobs && !s->scan_period_fixed &&
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->playback_movie_ns < PLAYBACK_LCD_HOLD_NS;
    return movie ? MIN(s->scan_period_ns, PLAYBACK_LCD_PERIOD_NS) : s->scan_period_ns;
}

static bool playback_resize_transfer(NikonZ9State *s, uint32_t value)
{
    const uint32_t *a = s->engine1542_config[1];
    unsigned w = a[0x4c / 4], h = a[0x50 / 4], pitch = a[0x38 / 4], cpitch = a[0x3c / 4];
    unsigned outputs = (value >> 8) & 0x7f;
    unsigned in_fmt = a[3] >> 28;               /* 7: NV16, 3: NV12 */
    unsigned in_sub = in_fmt == 3 ? 2 : 1;
    if (s->engine1542_playback_disabled || !outputs || (value & 3) != 1 ||
        (in_fmt != 7 && in_fmt != 3) || !w || !h || (w & 1) ||
        w > 8192 || h > 8192 || pitch < w || pitch > 32768 || cpitch < w || cpitch > 32768 ||
        s->engine1542_pending[1] || s->engine1543_active[0] || s->engine1543_active[1] ||
        s->capture_nv16_requested) {
        fprintf(stderr, "Z9_1542_PLAYBACK_REJECT value=%x a3=%x in=%ux%u pitch=%u/%u pending=%x active=%d/%d\n",
                value, a[3], w, h, pitch, cpitch, s->engine1542_pending[1],
                s->engine1543_active[0], s->engine1543_active[1]);
        return false;
    }
    uint64_t py = capture_nv16_address(a, 0x20), pc = capture_nv16_address(a, 0x28);
    uint64_t ny = (uint64_t)pitch * h, nc = (uint64_t)cpitch * (h / in_sub);
    if (!playback_span(s, py, ny) || !playback_span(s, pc, nc)) {
        return false;
    }
    g_autofree uint8_t *in = g_malloc(ny + nc);
    if (address_space_read(&address_space_memory, py, MEMTXATTRS_UNSPECIFIED, in, ny) != MEMTX_OK ||
        address_space_read(&address_space_memory, pc, MEMTXATTRS_UNSPECIFIED, in + ny, nc) != MEMTX_OK) {
        return false;
    }
    unsigned done = 0, skipped = 0;
    for (unsigned k = 0; k < 7; k++) {
        if (!(outputs & (1u << k))) {
            continue;
        }
        const uint32_t *b = s->engine1542_config[3 + k];
        const uint32_t *f = s->engine1542_config[15 + k];
        uint64_t oy = capture_nv16_address(b, 0x20), oc = capture_nv16_address(b, 0x28);
        unsigned ow = f[0x2c / 4], oh = f[0x30 / 4], op = b[0x38 / 4], ocp = b[0x3c / 4];
        /* ZR movie playback A1 NV12 -> B4 linear. F4=2 is also
         * seen on the 4:2:0 movie ring. Each 1280x720 slot is
         * 0x151800 bytes, not 0x1c2000. A full-height UV write
         * destroys 360 lines of the next slot's Y plane. */
        bool movie420 = in_fmt == 3 && k == 4 && b[3] == 0x11000000 &&
                        f[0] == 2 && ow == 1280 && oh == 720 &&
                        op == ow && ocp == ow && oc == oy + 0xe1000;
        unsigned sub = (f[0] == 0 || movie420) ? 2 : 1;
        if (!b[0x20 / 4] && !b[0x24 / 4]) {
            skipped++;  /* no RAM destination (B6: statistics/histogram feed) */
            continue;
        }
        if (!ow || !oh || (ow & 1) || ow > 8192 || oh > 8192 || op < ow || ocp < ow ||
            f[0x18 / 4] != w || f[0x1c / 4] != h || f[0x20 / 4] > 7 ||
            capture_nv16_coordinate(f, ow - 1, false) >= w ||
            capture_nv16_coordinate(f, oh - 1, true) >= h ||
            !playback_span(s, oy, (uint64_t)op * oh) ||
            !playback_span(s, oc, (uint64_t)ocp * (oh / sub))) {
            fprintf(stderr, "Z9_1542_PLAYBACK_SKIP out=%u geometry=%ux%u pitch=%u/%u in=%ux%u\n",
                    k, ow, oh, op, ocp, f[0x18 / 4], f[0x1c / 4]);
            continue;
        }
        g_autofree uint8_t *row = g_malloc(MAX(op, ocp));
        /* A running LUT pass first. This picture gets no record: it is no live view
         * and nothing says which table it holds. */
        dsp_pass_advance(s);
        shown_picture_write(s, SHOWN_BY_LV1, oy, oc, oh, op, sub);
        nikon_tm_buffer_lost(&s->timing_model, oy, (uint64_t)op * oh);
        nikon_tm_buffer_lost(&s->timing_model, oc, (uint64_t)ocp * (oh / sub));
        /* Reusing either plane invalidates the live-view LUT before the
         * first DMA. A playback frame is not a new preview generation. */
        if (s->preview_history.enabled) {
            playback_invalidate_plane(&s->preview_history, oy, ow, oh, op);
            playback_invalidate_plane(&s->preview_history, oc, ow, oh / sub, ocp);
        }
        for (unsigned r = 0; r < oh; r++) {
            unsigned sy = capture_nv16_coordinate(f, r, true);
            for (unsigned x = 0; x < ow; x++) {
                row[x] = in[(size_t)sy * pitch + capture_nv16_coordinate(f, x, false)];
            }
            address_space_write(&address_space_memory, oy + (uint64_t)r * op,
                                MEMTXATTRS_UNSPECIFIED, row, ow);
        }
        for (unsigned r = 0; r < oh / sub; r++) {
            unsigned sy = capture_nv16_coordinate(f, r * sub, true) / in_sub;
            for (unsigned x = 0; x < ow; x += 2) {
                unsigned sx = capture_nv16_coordinate(f, x, false) & ~1u;
                row[x] = in[ny + (size_t)sy * cpitch + sx];
                row[x + 1] = in[ny + (size_t)sy * cpitch + sx + 1];
            }
            address_space_write(&address_space_memory, oc + (uint64_t)r * ocp,
                                MEMTXATTRS_UNSPECIFIED, row, ow);
        }
        fprintf(stderr, "Z9_1542_PLAYBACK in=%ux%u y=%" PRIx64 " out=B%u %ux%u y=%" PRIx64
                " c=%" PRIx64 " pitch=%u; functional nearest resize\n", w, h, py, k, ow, oh, oy, oc, op);
        if (movie420) {
            s->playback_movie_jobs++;
            s->playback_movie_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        done++;
    }
    if (!done && !skipped) {
        return false;
    }
    /* Playback histogram (stock 0x4081b978, RGB matrix mode via B6): bin the
     * whole decoded input when the inline 15430100 stage is enabled, then
     * signal it like the LV raw pipeline does (pending[14] bit0). Uses the
     * A1 C pitch as the common stride only when Y and C pitches agree. */
    if ((s->engine1542_config[14][0] & 1) && pitch == cpitch) {
        raw_histogram_image(s, 3, in, in + ny, w, h, pitch, in_sub == 2);
        s->engine1542_pending[14] |= 1;
        s->engine1542_playback_histograms++;
        fprintf(stderr, "Z9_1542_PLAYBACK_HISTOGRAM a1 cfg=%x,%x,%x,%x,%x planes=%u\n",
                s->engine1542_config[14][0], s->engine1542_config[14][1], s->engine1542_config[14][2],
                s->engine1542_config[14][3], s->engine1542_config[14][4], s->raw_histogram_planes);
    }
    s->engine1542_playback_jobs++;
    s->engine1542_config[1][1] = value;
    s->engine1542_pending[1] |= 0x11;
    raw_pipeline_irq_update(s);
    return true;
}

#endif
